// lucid's stub: resident at 0x8c004000 (dcload's place), no OS, the serial port and a Broadband Adapter polled with interrupts masked. It
// takes programs from the PC (written where they say, through the cache, written back before one runs), runs them, and while one runs answers
// its dcload syscalls over the link: KallistiOS finds dcload's magic, so the program's console output, /pc and GDB come here. A program's
// EXIT syscall brings it back. The PC is listened for on both; frames go to both until it answers on one, then only to that one
#include <lucid/core.h>
#include <lucid/messages.h>
#include <lucid/unpack.h>

#include <dc/dcload.h>
#include <dirent.h>
#include <stddef.h>
#include <string.h>

#include "../console/scif.h"
#include "../console/net.h"
#include "screen.h"

#ifndef LUCID_BAUD
#define LUCID_BAUD 781250
#endif
#define RTO 300

extern void lucid_restart( int code ) __attribute__( ( noreturn ) );
extern void lucid_cache_purge( void );
extern volatile uint32_t lucid_via; // (the header's: LUCID_VIA_, where the PC's last session came from; 0 none yet)
extern lucid_net* volatile lucid_network; // (the header's: the network's state, for a program's lucid)

static lucid_link channelLink;
static volatile int running = 0;
static uint32_t session = 0;
static int networked = 0; // (an adapter found)
static lucid_net netState;
static uint32_t inputVia = 0; // (where what the link is being given came from)

// (P2: the same memory, uncached; P1: cached. A program's memory is written through the cache, as everything else the stub does with it:
// every way into the stub writes the cache back first, and so does running a program)
#define UNCACHED( a ) ( ( a ) | 0xA0000000u )
#define CACHED( a ) ( ( a ) | 0x80000000u )
static void purgeCaches( void ) { ( (void ( * )( void )) UNCACHED( ( (uint32_t) &lucid_cache_purge ) & 0x1FFFFFFFu ) )(); }

// a millisecond clock from TMU2 counting down at a quarter of the peripheral clock (12,500 a millisecond): the stub's own, free, while it
// is in charge; KallistiOS's while a program runs, only read: what passed between two looks, its reload allowed for (a reload that
// changed, a program's start: looked at again from there; a second at most a look). Stopped, or on another clock (a program's doing):
// the turns of the loop, counted against TMU2 at the start
#define TSTR ( *(volatile uint8_t*) 0xFFD80004u )
#define TCOR2 ( *(volatile uint32_t*) 0xFFD80020u )
#define TCNT2 ( *(volatile uint32_t*) 0xFFD80024u )
#define TCR2 ( *(volatile uint16_t*) 0xFFD80028u )
static uint32_t perMs = 1000, sub = 0, ms = 0, lastCount = 0, lastReload = 0, ticks = 0;
static inline void tick( void ) {
	if ( !( TSTR & 4 ) || ( TCR2 & 7 ) ) {
		if ( ++sub >= perMs ) { sub = 0; ++ms; }
		return;
	}
	const uint32_t count = TCNT2, reload = TCOR2;
	if ( reload == lastReload && count <= reload ) {
		const uint32_t passed = count <= lastCount ? lastCount - count : lastCount + ( reload - count ) + 1;
		ticks += passed < 12500000u ? passed : 12500000u;
		if ( ticks >= 12500u ) {
			ms += ticks / 12500u;
			ticks %= 12500u;
		}
	}
	lastCount = count;
	lastReload = reload;
}

// TMU2 the stub's: free, from all ones
static void startClock( void ) {
	TSTR &= (uint8_t) ~4;
	TCR2 = 0;
	TCOR2 = 0xFFFFFFFFu;
	TCNT2 = 0xFFFFFFFFu;
	TSTR |= 4;
	lastCount = TCNT2;
	lastReload = TCOR2;
}

// what was received and not yet taken (the FIFO holds 16 bytes): more than a window's frames, which wait here whole when unpacking is slower
// than the port
static uint8_t ring[8192];
static uint32_t ringHead = 0, ringTail = 0;
static inline void drainReceive( void ) {
	int c;
	while ( ( c = scif_read_byte() ) >= 0 ) {
		const uint32_t next = ( ringHead + 1 ) % sizeof( ring );
		if ( next == ringTail ) break;
		ring[ringHead] = (uint8_t) c;
		ringHead = next;
	}
}

static void onWrite( void* user, const uint8_t* bytes, size_t size ) {
	(void) user;
	if ( networked && lucid_via != LUCID_VIA_SERIAL ) net_send( bytes, size, ms );
	if ( lucid_via == LUCID_VIA_NET ) return;
	while ( size-- ) {
		while ( ( ( SCIF_FDR >> 8 ) & 0x1F ) >= 16 ) drainReceive();
		SCIF_FTDR = *bytes++;
		SCIF_FSR = (uint16_t) ( SCIF_FSR & ~( SCIF_FSR_TDFE | SCIF_FSR_TEND ) );
	}
}

// a datagram from the network: a frame, whole
static void onDatagram( const uint8_t* data, size_t size ) {
	inputVia = LUCID_VIA_NET;
	lucid_link_input( &channelLink, data, size, ms );
}

// a PC's session: on the transport its HELLO came by, from now on
static void onSession( void* user, const lucid_hello* peer ) {
	(void) user;
	(void) peer;
	lucid_via = inputVia;
	if ( inputVia == LUCID_VIA_NET ) net_adopt();
}

// text put together, up to `end`: what comes after it returned
static char* add( char* to, const char* end, const char* text ) {
	while ( *text && to < end ) *to++ = *text++;
	return to;
}
static char* addNumber( char* to, const char* end, int32_t value ) {
	char digits[12];
	int d = 0;
	uint32_t v = value < 0 ? 0u - (uint32_t) value : (uint32_t) value;
	do { digits[d++] = (char) ( '0' + v % 10 ); v /= 10; } while ( v );
	if ( value < 0 ) digits[d++] = '-';
	while ( d && to < end ) *to++ = digits[--d];
	return to;
}

// what went wrong on the stub's side, said when it changes (at most each second)
static void report( void ) {
	static uint32_t saidErrors = 0, saidOverruns = 0, saidAt = 0;
	if ( ( channelLink.errors == saidErrors && scif_overruns == saidOverruns ) || ms - saidAt < 1000 ) return;
	if ( !lucid_link_ready( &channelLink ) || !lucid_link_space( &channelLink ) ) return;
	char m[64] = { LUCID_CONTROL_INFO };
	const char* end = m + sizeof( m );
	char* p = add( m + 1, end, "stub: bad frames " );
	p = addNumber( p, end, (int32_t) channelLink.errors );
	p = add( p, end, ", overruns " );
	p = addNumber( p, end, (int32_t) scif_overruns );
	const size_t n = (size_t) ( p - m );
	if ( lucid_link_send( &channelLink, LUCID_CHANNEL_CONTROL, LUCID_END, m, n, ms ) == 0 ) {
		saidErrors = channelLink.errors;
		saidOverruns = scif_overruns;
		saidAt = ms;
	}
}

// a result to send, made where the link cannot be called (in its own callback): sent from the next turn
static struct { int due; int32_t code; const char* text; } pending;
static void sendPending( void );

// one turn: what arrived goes to the link, and its timers
static void service( void ) {
	drainReceive();
	uint8_t chunk[64];
	size_t n = 0;
	while ( n < sizeof( chunk ) && ringTail != ringHead ) {
		chunk[n++] = ring[ringTail];
		ringTail = ( ringTail + 1 ) % sizeof( ring );
	}
	tick();
	inputVia = LUCID_VIA_SERIAL;
	if ( n ) lucid_link_input( &channelLink, chunk, n, ms );
	if ( networked ) net_poll( ms, onDatagram );
	lucid_link_poll( &channelLink, ms );
	if ( pending.due ) sendPending();
	report();
}

// until the condition holds, or `limit` ms (0: forever): false if it did not
#define UNTIL( condition, limit ) ( { \
	const uint32_t until_from = ms; \
	int until_ok = 1; \
	while ( !( condition ) ) { \
		if ( ( limit ) && ms - until_from >= ( limit ) ) { until_ok = 0; break; } \
		service(); \
	} \
	until_ok; } )

// a message of a head and data, a frame at a time as the window has room
static int sendMessage( uint8_t channel, const void* head, size_t headSize, const void* data, size_t dataSize, uint32_t limit ) {
	static uint8_t frame[LUCID_MAX_PAYLOAD];
	if ( !UNTIL( lucid_link_ready( &channelLink ), limit ) ) return -1;
	size_t at = 0;
	const size_t total = headSize + dataSize;
	do {
		if ( !UNTIL( lucid_link_space( &channelLink ), limit ) ) return -1;
		const size_t payload = lucid_link_payload( &channelLink );
		size_t n = 0;
		while ( n < payload && at + n < total ) {
			const size_t i = at + n;
			frame[n++] = i < headSize ? ( (const uint8_t*) head )[i] : ( (const uint8_t*) data )[i - headSize];
		}
		if ( lucid_link_send( &channelLink, channel, at + n == total ? LUCID_END : 0, frame, n, ms ) != 0 ) return -1;
		at += n;
	} while ( at < total );
	return 0;
}

static void put32( uint8_t* p, uint32_t v ) { p[0] = (uint8_t) v; p[1] = (uint8_t) ( v >> 8 ); p[2] = (uint8_t) ( v >> 16 ); p[3] = (uint8_t) ( v >> 24 ); }
static uint32_t get32( const uint8_t* p ) { return (uint32_t) p[0] | (uint32_t) p[1] << 8 | (uint32_t) p[2] << 16 | (uint32_t) p[3] << 24; }

static void control( uint8_t type, int32_t value, const char* text ) {
	uint8_t head[5];
	head[0] = type;
	put32( head + 1, (uint32_t) value );
	sendMessage( LUCID_CHANNEL_CONTROL, head, 5, text, text ? strlen( text ) : 0, 2000 );
}

static void sendPending( void ) {
	uint8_t m[64] = { LUCID_CONTROL_RESULT };
	put32( m + 1, (uint32_t) pending.code );
	const size_t n = strnlen( pending.text, sizeof( m ) - 5 );
	memcpy( m + 5, pending.text, n );
	if ( lucid_link_ready( &channelLink ) && lucid_link_space( &channelLink ) && lucid_link_send( &channelLink, LUCID_CHANNEL_CONTROL, LUCID_END, m, 5 + n, ms ) == 0 ) pending.due = 0;
}
static void result( int32_t code, const char* text ) { pending.code = code; pending.text = text; pending.due = 1; }

// the reply to the file request being waited for: its id and result, then its data into a sink
static struct {
	uint32_t id;
	int waiting, done, headed;
	int32_t result;
	uint8_t head[8];
	size_t headSize;
	uint8_t* sink;
	size_t sinkSize, got;
} reply;

// GDB's bytes from the PC, until the stub reads them; how often the debugger went away
static uint8_t gdbIn[2048];
static uint32_t gdbHead = 0, gdbTail = 0, gdbGone = 0;

// an upload in progress (bad: 1 an address outside RAM, 2 packed bytes that did not unpack), and its packed run being unpacked
static struct {
	int active, bad;
	uint32_t entry, bytes, expected, crc, got, flags;
	char name[40];
} upload;
// (the unpacker's state, LZMA's probabilities most of it, is needed only while an upload comes, when no program runs: it is kept at the
// top of main RAM, which a program has only once it starts (its stack), rather than in the stub's own place. A program is not uploaded
// there)
#define SCRATCH 0x0CFFE000u
_Static_assert( sizeof( lucid_unpack ) <= 0x0D000000u - SCRATCH, "the unpacker's state is bigger than the scratch at the top of RAM" );
static lucid_unpack* const unpack = (lucid_unpack*) CACHED( SCRATCH );
static uint32_t runEntry = 0;

// what the screen says: the link, and the last program
enum { PROGRAM_NONE, PROGRAM_RECEIVING, PROGRAM_LOADED, PROGRAM_FAILED, PROGRAM_RUNNING, PROGRAM_EXITED };
static struct { int state; int32_t code; const char* failure; } program;
static struct { int ready, state, percent; uint32_t via, address; } shown;

static int inRam( uint32_t address, uint32_t size ) {
	const uint32_t p = address & 0x1FFFFFFFu;
	return p >= 0x0C010000u && p + size <= SCRATCH && p + size >= p;
}

static void onUpload( const uint8_t* m, size_t size ) {
	if ( size < 1 ) return;
	switch ( m[0] ) {
		case LUCID_UPLOAD_BEGIN: {
			memset( &upload, 0, sizeof( upload ) );
			if ( running ) { upload.bad = 1; break; } // (and the unpacker's scratch is the running program's)
			memset( unpack, 0, sizeof( *unpack ) );   // (a MORE before its PACKED: bad)
			upload.active = 1;
			program.state = PROGRAM_RECEIVING;
			upload.entry = get32( m + 1 );
			upload.bytes = get32( m + 5 );
			upload.expected = get32( m + 9 );
			upload.flags = get32( m + 13 );
			const size_t name = size > 17 ? ( size - 17 < sizeof( upload.name ) - 1 ? size - 17 : sizeof( upload.name ) - 1 ) : 0;
			memcpy( upload.name, m + 17, name );
		} break;
		case LUCID_UPLOAD_DATA: {
			if ( !upload.active || size < 5 ) break;
			const uint32_t address = get32( m + 1 ), n = (uint32_t) size - 5;
			if ( !inRam( address, n ) ) { upload.bad = 1; break; }
			// (a piece at a time, the FIFO read between: 16 bytes last 205 us at 781,250 baud)
			uint8_t* to = (uint8_t*) CACHED( address & 0x1FFFFFFFu );
			for ( uint32_t at = 0; at < n; at += 128 ) {
				const uint32_t k = n - at < 128 ? n - at : 128;
				memcpy( to + at, m + 5 + at, k );
				upload.crc = lucid_crc32( upload.crc, m + 5 + at, k );
				drainReceive();
			}
			upload.got += n;
		} break;
		case LUCID_UPLOAD_ZERO: {
			if ( !upload.active || size < 9 ) break;
			const uint32_t address = get32( m + 1 ), n = get32( m + 5 );
			if ( !inRam( address, n ) ) { upload.bad = 1; break; }
			uint8_t* to = (uint8_t*) CACHED( address & 0x1FFFFFFFu );
			for ( uint32_t at = 0; at < n; at += 256 ) {
				memset( to + at, 0, n - at < 256 ? n - at : 256 );
				drainReceive();
			}
		} break;
		case LUCID_UPLOAD_PACKED: {
			if ( !upload.active || size < 14 ) break;
			const uint32_t address = get32( m + 2 ), n = get32( m + 6 );
			if ( !inRam( address, n ) ) { upload.bad = 1; break; }
			lucid_unpack_begin( unpack, m[1], (uint8_t*) CACHED( address & 0x1FFFFFFFu ), n, get32( m + 10 ) );
		} break;
		case LUCID_UPLOAD_MORE: {
			if ( !upload.active ) break;
			// (256 bytes written at most between reads of the FIFO: a match of a few packed bytes can be 64 KB)
			size_t at = 1;
			do {
				const uint32_t from = unpack->at;
				at += lucid_unpack_input( unpack, m + at, size - at, 256 );
				upload.crc = lucid_crc32( upload.crc, unpack->out + from, unpack->at - from );
				upload.got += unpack->at - from;
				drainReceive();
			} while ( !unpack->bad && ( at < size || lucid_unpack_owed( unpack ) ) );
			if ( unpack->bad && !upload.bad ) upload.bad = 2;
		} break;
		case LUCID_UPLOAD_END: {
			if ( running ) { result( 2, "a program runs: reboot first" ); break; }
			const int ok = upload.active && !upload.bad && upload.got == upload.bytes && upload.crc == upload.expected;
			const char* text = ok                ? "loaded"
			                   : upload.bad == 1 ? "an address outside the program's RAM"
			                   : upload.bad == 2 ? "the packed bytes did not unpack"
			                                     : "the bytes did not add up";
			result( ok ? 0 : 1, text );
			program.state = ok ? PROGRAM_LOADED : PROGRAM_FAILED;
			program.failure = text;
			if ( ok && ( upload.flags & LUCID_UPLOAD_RUN ) ) runEntry = upload.entry;
			upload.active = 0;
		} break;
	}
}

// the screen, when what it would say has changed (from the stub's own turns: never while a program runs)
static void show( void ) {
	const int ready = lucid_link_ready( &channelLink );
	const int percent = program.state == PROGRAM_RECEIVING ? (int) ( upload.got / ( upload.bytes / 100 + 1 ) ) : 0;
	const uint32_t address = networked ? net_address() : 0;
	if ( ready == shown.ready && program.state == shown.state && percent == shown.percent && lucid_via == shown.via && address == shown.address ) return;
	char serial[32], net[40], pc[32], what[64];
	char* p = add( serial, serial + 31, "serial at " );
	*add( addNumber( p, serial + 31, LUCID_BAUD ), serial + 31, " baud" ) = 0;
	p = net;
	if ( !networked ) p = add( p, net + 39, "no network adapter" );
	else if ( !address ) p = add( p, net + 39, "network: asking for an address" );
	else
		for ( int shift = 24; shift >= 0; shift -= 8 ) {
			p = add( p, net + 39, shift == 24 ? "network at " : "." );
			p = addNumber( p, net + 39, (int32_t) ( ( address >> shift ) & 255 ) );
		}
	*p = 0;
	*add( pc, pc + 31, !ready ? "waiting for the PC" : lucid_via == LUCID_VIA_NET ? "the PC is here, by network" : "the PC is here, by serial" ) = 0;
	char* const end = what + 63;
	p = what;
	switch ( program.state ) {
		case PROGRAM_RECEIVING:
			p = add( add( add( p, end, "receiving " ), end, upload.name ), end, ", " );
			p = add( addNumber( p, end, percent ), end, "%" );
			break;
		case PROGRAM_LOADED: p = add( add( p, end, upload.name ), end, " loaded" ); break;
		case PROGRAM_FAILED: p = add( add( add( p, end, upload.name ), end, ": " ), end, program.failure ); break;
		case PROGRAM_RUNNING: p = add( add( p, end, "running " ), end, upload.name ); break;
		case PROGRAM_EXITED:
			p = add( add( p, end, upload.name ), end, " exited (" );
			p = add( addNumber( p, end, program.code ), end, ")" );
			break;
		default: break;
	}
	*p = 0;
	// (the font's ROM busy: again next turn)
	if ( ( screen_line( 0, "lucid", 255 ) | screen_line( 2, serial, 170 ) | screen_line( 3, net, 170 ) | screen_line( 5, pc, 170 ) |
	       screen_line( 6, what, 170 ) ) != 0 )
		return;
	shown.ready = ready;
	shown.state = program.state;
	shown.percent = percent;
	shown.via = lucid_via;
	shown.address = address;
}

// the screen as the display is now, cleared, and what the stub has to say on it
static void newScreen( void ) {
	screen_begin( drainReceive );
	shown.ready = -1;
	show();
}

// memory read or written for the PC (memory channel): a read answered from the stub's own turns, a write as it comes
static struct { int read, due, open; uint32_t address, size, at; int32_t status; } memory;

static uint8_t* memoryAt( uint32_t address, uint32_t size, int writing ) {
	const uint32_t p = address & 0x1FFFFFFFu;
	if ( p + size < p ) return NULL;
	if ( p >= ( writing ? 0x0C010000u : 0x0C000000u ) && p + size <= 0x0D000000u ) return (uint8_t*) CACHED( p );
	if ( p >= 0x05000000u && p + size <= 0x05800000u ) return (uint8_t*) UNCACHED( p ); // (video memory's 32-bit area)
	return NULL;
}

static void answerMemory( void ) {
	uint8_t head[8];
	const uint8_t* bytes = memory.read ? memoryAt( memory.address, memory.size, 0 ) : NULL;
	put32( head, memory.address );
	put32( head + 4, (uint32_t) ( memory.read && !bytes ? -1 : memory.status ) );
	memory.due = 0;
	sendMessage( LUCID_CHANNEL_MEMORY, head, 8, bytes, bytes ? memory.size : 0, 2000 );
}

static void reboot( void ) {
	scif_drain();
	( (void ( * )( void )) 0xA0000000u )();
}

static int onReceive( void* user, uint8_t channel, uint8_t flags, const uint8_t* data, size_t size ) {
	(void) user;
	switch ( channel ) {
		case LUCID_CHANNEL_UPLOAD: onUpload( data, size ); break;
		case LUCID_CHANNEL_GDB:
			if ( size == 0 ) { ++gdbGone; break; }
			for ( size_t i = 0; i < size; ++i ) {
				const uint32_t next = ( gdbHead + 1 ) % sizeof( gdbIn );
				if ( next == gdbTail ) return 1; // (no room: it comes again)
				gdbIn[gdbHead] = data[i];
				gdbHead = next;
			}
			break;
		case LUCID_CHANNEL_FILE: {
			if ( !reply.waiting ) break;
			size_t at = 0;
			while ( reply.headSize < 8 && at < size ) reply.head[reply.headSize++] = data[at++];
			if ( reply.headSize == 8 && !reply.headed ) {
				reply.headed = 1;
				if ( get32( reply.head ) != reply.id ) { reply.headSize = 0; reply.headed = 0; break; } // (another's)
				reply.result = (int32_t) get32( reply.head + 4 );
			}
			for ( ; at < size; ++at ) if ( reply.got < reply.sinkSize ) reply.sink[reply.got++] = data[at];
			if ( ( flags & LUCID_END ) && reply.headed ) reply.done = 1;
		} break;
		case LUCID_CHANNEL_CONTROL:
			if ( size < 1 ) break;
			if ( data[0] == LUCID_CONTROL_REBOOT ) reboot();
			// (a program that is not lucid's own cannot be asked to stop: the console starts again instead)
			if ( data[0] == LUCID_CONTROL_EXIT && running ) reboot();
			if ( data[0] == LUCID_CONTROL_PEEK && size >= 9 ) {
				memory.address = get32( data + 1 );
				memory.size = get32( data + 5 );
				memory.read = memory.due = 1;
			}
			if ( data[0] == LUCID_CONTROL_PING && size >= 5 ) {
				uint8_t pong[5] = { LUCID_CONTROL_PONG };
				memcpy( pong + 1, data + 1, 4 );
				lucid_link_send( &channelLink, LUCID_CHANNEL_CONTROL, LUCID_END, pong, 5, ms );
			}
			break;
		case LUCID_CHANNEL_MEMORY: {
			// (a write: its address first, then its bytes over as many frames as it takes; answered once it is all here)
			size_t at = 0;
			if ( !memory.open ) {
				if ( size < 4 ) break;
				memory.address = memory.at = get32( data );
				memory.status = 0;
				memory.open = 1;
				at = 4;
			}
			uint8_t* to = memoryAt( memory.at, (uint32_t) ( size - at ), 1 );
			if ( !to || running ) memory.status = -1;
			else
				for ( size_t k = 0; at + k < size; k += 256 ) {
					memcpy( to + k, data + at + k, size - at - k < 256 ? size - at - k : 256 );
					drainReceive();
				}
			memory.at += (uint32_t) ( size - at );
			if ( flags & LUCID_END ) {
				memory.open = memory.read = 0;
				memory.due = 1;
			}
		} break;
		default: break; // (console lines: a program that is not lucid's has none)
	}
	return 0;
}

static void startLink( void ) {
	static const lucid_callbacks callbacks = { NULL, onWrite, onReceive, onSession };
	lucid_hello self;
	memset( &self, 0, sizeof( self ) );
	self.role = LUCID_ROLE_STUB;
	self.session = ++session;
	self.capabilities = LUCID_UNPACKS;
	strcpy( self.name, "lucid stub" );
	lucid_link_init( &channelLink, &callbacks, &self, RTO, ms );
}

// a dcload request, waited for: its result, its data in `sink`
static int32_t request( uint8_t command, const void* args, size_t argsSize, const void* data, size_t dataSize, void* sink, size_t sinkSize ) {
	static uint32_t id = 0;
	uint8_t head[64];
	put32( head, ++id );
	head[4] = command;
	memcpy( head + 5, args, argsSize );
	memset( &reply, 0, sizeof( reply ) );
	reply.id = id;
	reply.sink = (uint8_t*) sink;
	reply.sinkSize = sink ? sinkSize : 0;
	reply.waiting = 1;
	int32_t result = -1;
	// (no PC to answer: it fails after a while rather than hold the program for ever)
	if ( sendMessage( LUCID_CHANNEL_FILE, head, 5 + argsSize, data, dataSize, 5000 ) == 0 && UNTIL( reply.done, 0 ) ) result = reply.result;
	reply.waiting = 0;
	return result;
}

// a request with a path after its arguments
static int32_t pathRequest( uint8_t command, const void* args, size_t argsSize, const char* path, void* sink, size_t sinkSize ) {
	return request( command, args, argsSize, path, strlen( path ) + 1, sink, sinkSize );
}

static void putStat( dcload_stat_t* out, const uint8_t* words ) {
	int32_t w[LUCID_STAT_WORDS];
	for ( int i = 0; i < LUCID_STAT_WORDS; ++i ) w[i] = (int32_t) get32( words + 4 * i );
	memset( out, 0, sizeof( *out ) );
	out->st_dev = (unsigned short) w[0];
	out->st_ino = (unsigned short) w[1];
	out->st_mode = w[2];
	out->st_nlink = (unsigned short) w[3];
	out->st_uid = (unsigned short) w[4];
	out->st_gid = (unsigned short) w[5];
	out->st_rdev = (unsigned short) w[6];
	out->st_size = w[7];
	out->atime = w[8];
	out->mtime = w[9];
	out->ctime = w[10];
	out->st_blksize = w[11];
	out->st_blocks = w[12];
}

// dcload's syscall, from a running program (interrupts masked by its caller)
int lucid_syscall( int command, void* p1, void* p2, void* p3 ) {
	uint8_t args[16];
	static uint8_t words[4 * LUCID_STAT_WORDS];
	// (on the network, its adapter taken by the program's own networking: nothing reaches the PC until the program ends. Its calls answered at
	// once, output taken and the rest failed, rather than each after a wait)
	if ( command != DCLOAD_EXIT && command != DCLOAD_ASSIGNWRKMEM && command != DCLOAD_GETHOSTINFO && lucid_via == LUCID_VIA_NET && networked &&
	     !net_alive() )
		return command == DCLOAD_WRITE && ( (int) p1 == 1 || (int) p1 == 2 ) ? (int) (size_t) p3 : -1;
	switch ( command ) {
		// (0 as serial dcload: KallistiOS leaves the port alone; its 64 KB of work memory taken and not used, as refused KallistiOS frees it,
		// keeps the pointer, and frees it again at its end, over whatever has the memory by then)
		case DCLOAD_ASSIGNWRKMEM: return 0;
		case DCLOAD_GETHOSTINFO: return -1;
		case DCLOAD_EXIT: lucid_restart( (int) p1 );
		case DCLOAD_WRITE: {
			const int handle = (int) p1;
			if ( handle == 1 || handle == 2 ) {
				// (output: on the log, not waited for)
				if ( sendMessage( LUCID_CHANNEL_LOG, NULL, 0, p2, (size_t) p3, 200 ) != 0 ) return (int) (size_t) p3;
				// (listening until it is acknowledged, a little while: the PC's own frames come with the ack, and the port is not read again
				// until the program next calls)
				UNTIL( lucid_link_idle( &channelLink ), 20 );
				return (int) (size_t) p3;
			}
			put32( args, (uint32_t) handle );
			return request( LUCID_DCLOAD_WRITE, args, 4, p2, (size_t) p3, NULL, 0 );
		}
		case DCLOAD_READ: {
			put32( args, (uint32_t) (int) p1 );
			put32( args + 4, (uint32_t) (size_t) p3 );
			return request( LUCID_DCLOAD_READ, args, 8, NULL, 0, p2, (size_t) p3 );
		}
		case DCLOAD_OPEN:
			put32( args, (uint32_t) (int) p2 );
			put32( args + 4, (uint32_t) (int) p3 );
			return pathRequest( LUCID_DCLOAD_OPEN, args, 8, (const char*) p1, NULL, 0 );
		case DCLOAD_CLOSE:
		case DCLOAD_CLOSEDIR:
		case DCLOAD_REWINDDIR:
			put32( args, (uint32_t) (int) p1 );
			return request( (uint8_t) command, args, 4, NULL, 0, NULL, 0 );
		case DCLOAD_CREAT:
		case DCLOAD_CHMOD:
			put32( args, (uint32_t) (int) p2 );
			return pathRequest( (uint8_t) command, args, 4, (const char*) p1, NULL, 0 );
		case DCLOAD_LINK: {
			// (two paths, each with its zero)
			static char both[512];
			const size_t a = strlen( (const char*) p1 ) + 1, b = strlen( (const char*) p2 ) + 1;
			if ( a + b > sizeof( both ) ) return -1;
			memcpy( both, p1, a );
			memcpy( both + a, p2, b );
			return request( LUCID_DCLOAD_LINK, NULL, 0, both, a + b, NULL, 0 );
		}
		case DCLOAD_UNLINK:
		case DCLOAD_CHDIR:
		case DCLOAD_OPENDIR:
			return pathRequest( (uint8_t) command, NULL, 0, (const char*) p1, NULL, 0 );
		case DCLOAD_LSEEK:
			put32( args, (uint32_t) (int) p1 );
			put32( args + 4, (uint32_t) (int) p2 );
			put32( args + 8, (uint32_t) (int) p3 );
			return request( LUCID_DCLOAD_LSEEK, args, 12, NULL, 0, NULL, 0 );
		case DCLOAD_FSTAT: {
			put32( args, (uint32_t) (int) p1 );
			const int32_t r = request( LUCID_DCLOAD_FSTAT, args, 4, NULL, 0, words, sizeof( words ) );
			if ( r == 0 && reply.got == sizeof( words ) ) putStat( (dcload_stat_t*) p2, words );
			return r;
		}
		case DCLOAD_STAT: {
			const int32_t r = pathRequest( LUCID_DCLOAD_STAT, NULL, 0, (const char*) p1, words, sizeof( words ) );
			if ( r == 0 && reply.got == sizeof( words ) ) putStat( (dcload_stat_t*) p2, words );
			return r;
		}
		case DCLOAD_TIME: return request( LUCID_DCLOAD_TIME, NULL, 0, NULL, 0, NULL, 0 );
		case DCLOAD_UTIME: {
			// (a struct utimbuf: two 64-bit times, or none for now)
			const int64_t* times = (const int64_t*) p2;
			put32( args, times ? 1 : 0 );
			put32( args + 4, times ? (uint32_t) times[0] : 0 );
			put32( args + 8, times ? (uint32_t) times[1] : 0 );
			return pathRequest( LUCID_DCLOAD_UTIME, args, 12, (const char*) p1, NULL, 0 );
		}
		case DCLOAD_READDIR: {
			// (a dirent of the stub's, its name where KallistiOS's struct has it)
			static union { struct dirent d; uint8_t room[sizeof( struct dirent ) + 256]; } entry;
			put32( args, (uint32_t) (int) p1 );
			memset( &entry, 0, sizeof( entry ) );
			const int32_t r = request( LUCID_DCLOAD_READDIR, args, 4, NULL, 0, entry.d.d_name, 255 );
			if ( r != 1 ) return 0;
			entry.d.d_name[reply.got] = 0;
			return (int) (uintptr_t) &entry.d;
		}
		case DCLOAD_GDBPACKET: {
			// (GDB's bytes both ways: what is given is sent; if something is wanted, what has come, waited for)
			const size_t in = (size_t) p2 >> 16, out = (size_t) p2 & 0xFFFF;
			if ( in && sendMessage( LUCID_CHANNEL_GDB, NULL, 0, p1, in, 0 ) != 0 ) return -1;
			if ( !p3 || !out ) return 0;
			// (until the debugger says something, or goes away: none then)
			const uint32_t gone = gdbGone;
			UNTIL( gdbHead != gdbTail || gdbGone != gone, 0 );
			size_t n = 0;
			while ( n < out && gdbTail != gdbHead ) {
				( (uint8_t*) p3 )[n++] = gdbIn[gdbTail];
				gdbTail = ( gdbTail + 1 ) % sizeof( gdbIn );
			}
			return (int) n;
		}
		default: return -1;
	}
}

// what was sent, acknowledged (a program about to run, which will not answer for the stub)
static void flush( void ) { UNTIL( !lucid_link_ready( &channelLink ) || lucid_link_idle( &channelLink ), 2000 ); }

static void run( uint32_t entry ) {
	program.state = PROGRAM_RUNNING;
	show();
	UNTIL( !pending.due, 2000 );
	uint8_t at[5] = { LUCID_CONTROL_RUNNING };
	put32( at + 1, entry );
	sendMessage( LUCID_CHANNEL_CONTROL, at, 5, NULL, 0, 2000 );
	flush();
	purgeCaches();
	running = 1;
	const int code = ( (int ( * )( void )) entry )();
	lucid_restart( code ); // (a program that returned without the EXIT syscall)
}

static void loop( void ) {
	for ( ;; ) {
		service();
		show();
		if ( memory.due ) answerMemory();
		if ( runEntry ) {
			const uint32_t entry = runEntry;
			runEntry = 0;
			run( entry );
		}
	}
}

static uint32_t seed( void ) {
	// (the RTC's seconds and the timer: another each start)
	const uint32_t rtc = ( *(volatile uint32_t*) 0xA0710000u << 16 ) | ( *(volatile uint32_t*) 0xA0710004u & 0xFFFF );
	return rtc ^ TCNT2;
}

// the stub's clock started, and how often the idle loop goes round in 20 ms of it (the clock when TMU2 can't be)
static void calibrate( void ) {
	startClock();
	uint32_t turns = 0;
	while ( 0xFFFFFFFFu - TCNT2 < 12500u * 20 ) {
		drainReceive();
		++turns;
	}
	session = seed() << 8;
	perMs = turns / 20 ? turns / 20 : 1;
	lastCount = TCNT2;
}

void lucid_stub_main( void ) {
	purgeCaches(); // (the caches on: the clock is counted against how fast the loop goes with them)
	scif_init( LUCID_BAUD );
	newScreen();
	calibrate();
	networked = net_start( &netState, ms ) == 0;
	lucid_network = networked ? &netState : NULL;
	shown.ready = -1; // (the screen again: an adapter, or none)
	startLink();
	loop();
}

// back from a program: the port as the stub left it, and a new session (a lucid program had its own on the same port)
void lucid_stub_after( int code ) {
	purgeCaches(); // (as they were counted with, whatever the program left; and what it left written back before an upload writes over it)
	running = 0;
	scif_init( LUCID_BAUD );
	startClock();
	// (the network as a program's lucid left it; or started again, after a program's own networking had it)
	if ( networked && net_attach( &netState, ms ) != 0 ) net_start( &netState, ms );
	ringHead = ringTail = 0;
	gdbHead = gdbTail = 0;
	program.state = PROGRAM_EXITED;
	program.code = code;
	newScreen();
	startLink();
	if ( UNTIL( lucid_link_ready( &channelLink ), 5000 ) ) control( LUCID_CONTROL_EXITED, code, NULL );
	loop();
}

// (what the compiler may call: no C library here)
void* memcpy( void* d, const void* s, size_t n ) { uint8_t* a = d; const uint8_t* b = s; while ( n-- ) *a++ = *b++; return d; }
void* memset( void* d, int c, size_t n ) { uint8_t* a = d; while ( n-- ) *a++ = (uint8_t) c; return d; }
size_t strlen( const char* s ) { size_t n = 0; while ( s[n] ) ++n; return n; }
int memcmp( const void* a, const void* b, size_t n ) {
	const uint8_t *x = a, *y = b;
	for ( ; n; --n, ++x, ++y )
		if ( *x != *y ) return *x - *y;
	return 0;
}
size_t strnlen( const char* s, size_t m ) { size_t n = 0; while ( n < m && s[n] ) ++n; return n; }
char* strcpy( char* d, const char* s ) { char* a = d; while ( ( *a++ = *s++ ) ) {} return d; }
