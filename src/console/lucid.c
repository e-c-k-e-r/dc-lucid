// lucid in a KallistiOS program (see lucid/lucid.h). The serial port is the program's now: its receive and transmit interrupts fill and empty
// rings; a thread owns the link and is the only one that touches it; the program's threads only touch rings and a request slot. dcload's
// transport is replaced, so KallistiOS's /pc and console output come here: output is queued, a file request waits on a semaphore while the
// link thread carries it. GDB's packets come from the stub's exception handler with interrupts off: then the link is run there, polled. Or,
// when the stub reaches the PC by network, the adapter is: the stub's driver state carried on (net.c), polled from the same places; or, if
// the program's own networking (KallistiOS's) has the adapter, its driver, which fills the receive ring as the serial port's interrupt does
#include <lucid/core.h>
#include <lucid/lucid.h>
#include <lucid/messages.h>
#include <lucid/pack.h>

#include "net.h"
#include "scif.h"

// (lucid's frames on KallistiOS's networking: there if the program asked for them, LUCID_KOS_NET)
#pragma weak net_kos_start
#pragma weak net_kos_stop
#pragma weak net_kos_poll

#include <arch/arch.h>
#include <arch/gdb.h>
#include <arch/irq.h>
#include <arch/timer.h>
#include <dc/dcload.h>
#include <kos/mutex.h>
#include <kos/sem.h>
#include <kos/thread.h>
#include <stdlib.h>
#include <string.h>

// a ring of bytes, one reader and one writer (more writers: under irq_disable)
typedef struct { uint8_t* data; uint32_t size, head, tail; } ring_t;
static inline uint32_t ringUsed( const ring_t* r ) { return ( r->head - r->tail ) & ( r->size - 1 ); }
static inline uint32_t ringFree( const ring_t* r ) { return r->size - 1 - ringUsed( r ); }
static inline int ringPush( ring_t* r, uint8_t b ) {
	const uint32_t next = ( r->head + 1 ) & ( r->size - 1 );
	if ( next == r->tail ) return 0;
	r->data[r->head] = b;
	r->head = next;
	return 1;
}
static inline int ringPop( ring_t* r ) {
	if ( r->head == r->tail ) return -1;
	const int b = r->data[r->tail];
	r->tail = ( r->tail + 1 ) & ( r->size - 1 );
	return b;
}
static size_t ringRead( ring_t* r, uint8_t* out, size_t max ) {
	size_t n = 0;
	int b;
	while ( n < max && ( b = ringPop( r ) ) >= 0 ) out[n++] = (uint8_t) b;
	return n;
}
// (several writers: all of it or none)
static int ringWriteAll( ring_t* r, const uint8_t* data, size_t size ) {
	const irq_mask_t old = irq_disable();
	int ok = ringFree( r ) >= size;
	if ( ok ) for ( size_t i = 0; i < size; ++i ) ringPush( r, data[i] );
	irq_restore( old );
	return ok;
}

static uint8_t rxData[8192], txData[8192], logData[8192], consoleOutData[8192], consoleInData[8192], gdbInData[2048], gdbOutData[2048];
static ring_t rx = { rxData, sizeof( rxData ), 0, 0 }, tx = { txData, sizeof( txData ), 0, 0 }, logRing = { logData, sizeof( logData ), 0, 0 };
static ring_t consoleOut = { consoleOutData, sizeof( consoleOutData ), 0, 0 }, consoleIn = { consoleInData, sizeof( consoleInData ), 0, 0 };
static ring_t gdbIn = { gdbInData, sizeof( gdbInData ), 0, 0 }, gdbOut = { gdbOutData, sizeof( gdbOutData ), 0, 0 };

static lucid_link link_;
static volatile int running = 0, busy = 0, polled = 0;
static kthread_t* thread = NULL;
static char programName[32];
static void ( *exitHandler )( void ) = NULL;
static volatile int exitAsked = 0, shotAsked = 0, breakAsked = 0, gdbSeen = 0;
static volatile uint32_t gdbGone = 0; // (how often the debugger went away)
static volatile uint32_t lastNow = 0;
static int viaNet = 0; // (the network, not the serial port: 1 by the stub's driver, carried on; 2 by KallistiOS's)

// the port's interrupts: what came into the receive ring, the transmit ring into the FIFO (its interrupt only while there is some)
static void drainFifo( void ) {
	int c;
	while ( ( c = scif_read_byte() ) >= 0 ) ringPush( &rx, (uint8_t) c );
}
static void fillFifo( void ) {
	while ( ( ( SCIF_FDR >> 8 ) & 0x1F ) < 16 ) {
		const int b = ringPop( &tx );
		if ( b < 0 ) { SCIF_SCR = (uint16_t) ( SCIF_SCR & ~0x80 ); break; } // (nothing more: its interrupt off)
		SCIF_FTDR = (uint8_t) b;
	}
	SCIF_FSR = (uint16_t) ( SCIF_FSR & ~( SCIF_FSR_TDFE | SCIF_FSR_TEND ) );
}
static void onReceiveIrq( irq_t code, irq_context_t* context, void* data ) { drainFifo(); }
static void onTransmitIrq( irq_t code, irq_context_t* context, void* data ) { fillFifo(); }

static uint32_t polledMs = 0;

// the link's bytes out: into the ring, its interrupt on; a full ring is emptied here (the FIFO polled, what comes meanwhile kept). On the
// network: a frame, a datagram
static void onWrite( void* user, const uint8_t* bytes, size_t size ) {
	if ( viaNet ) {
		net_send( bytes, size, polled ? polledMs : lastNow );
		return;
	}
	for ( size_t i = 0; i < size; ++i ) {
		while ( !ringPush( &tx, bytes[i] ) ) {
			const irq_mask_t old = irq_disable();
			drainFifo();
			fillFifo();
			irq_restore( old );
		}
	}
	if ( polled ) {
		while ( ringUsed( &tx ) ) { drainFifo(); fillFifo(); }
	} else {
		const irq_mask_t old = irq_disable();
		SCIF_SCR = (uint16_t) ( SCIF_SCR | 0x80 );
		fillFifo();
		irq_restore( old );
	}
}

// the file request a program's thread waits for: sent by the link thread, its reply into a sink
static mutex_t fileMutex = MUTEX_INITIALIZER;
static semaphore_t fileDone;
static struct {
	volatile int state; // 0 none, 1 to send, 2 sent, 3 answered
	uint32_t id;
	uint8_t head[32];
	size_t headSize;
	const uint8_t* data;
	size_t dataSize, at;
	uint8_t* sink;
	size_t sinkSize, got;
	uint8_t replyHead[8];
	size_t replyHeadSize;
	int32_t result;
} file;

// a profile: where the program was each time TMU1 (a timer KallistiOS leaves to programs) ran out, kept for the link thread to send
#define SAMPLES 2048
static volatile uint32_t samples[SAMPLES];
static volatile uint32_t sampleHead = 0, sampleTail = 0, sampled = 0, sampleLost = 0;
static volatile uint32_t profileAsked = 0xFFFFFFFFu; // (a rate asked for, 0 a stop; none, all ones)
static int profiling = 0, profileEnding = 0;

static void onSample( irq_t source, irq_context_t* context, void* data ) {
	(void) source;
	(void) data;
	timer_clear( TMU1 );
	const uint32_t next = ( sampleHead + 1 ) & ( SAMPLES - 1 );
	if ( next == sampleTail ) ++sampleLost;
	else {
		samples[sampleHead] = context->pc;
		sampleHead = next;
	}
	++sampled;
}

// (from the link thread: started at a rate, or stopped, answered with PROFILED once what was taken has gone)
static void profile( uint32_t rate ) {
	timer_disable_ints( TMU1 );
	timer_stop( TMU1 );
	profileEnding = !rate;
	profiling = 0;
	if ( !rate ) return;
	sampleHead = sampleTail = sampled = sampleLost = 0;
	irq_set_handler( EXC_TMU1_TUNI1, onSample, NULL );
	timer_prime( TMU1, rate, 1 );
	timer_start( TMU1 );
	profiling = 1;
}

// memory read or written for the PC (the memory channel): a write as it comes, a read and the answers sent from the link thread's turns
static struct { int open, due, read; uint32_t address, size, at, sent; int32_t status; uint8_t head[8]; const uint8_t* bytes; } memory;

static uint8_t* memoryAt( uint32_t address, uint32_t size, int writing ) {
	const uint32_t p = address & 0x1FFFFFFFu;
	if ( p + size < p ) return NULL;
	if ( p >= ( writing ? 0x0C010000u : 0x0C000000u ) && p + size <= 0x0D000000u ) return (uint8_t*) ( 0x80000000u | p );
	if ( p >= 0x05000000u && p + size <= 0x05800000u ) return (uint8_t*) ( 0xA0000000u | p ); // (video memory's 32-bit area)
	return NULL;
}

static void answerMemory( void ) {
	memory.bytes = memory.read ? memoryAt( memory.address, memory.size, 0 ) : NULL;
	const uint32_t status = (uint32_t) ( memory.read && !memory.bytes ? -1 : memory.status );
	for ( int b = 0; b < 4; ++b ) {
		memory.head[b] = (uint8_t) ( memory.address >> ( 8 * b ) );
		memory.head[4 + b] = (uint8_t) ( status >> ( 8 * b ) );
	}
	if ( !memory.bytes ) memory.size = 0;
	memory.sent = 0;
	memory.due = 1;
}

// sockets (lucid.h): the ports listened on (each said to the PC once a session), and the connections (0: a free one), their bytes in rings
// both ways (had at the first lucid_listen). The program reads and writes them, the link thread fills and empties them; what one does
// to the other's state, with interrupts off
#define LISTENS 4
#define CONNECTIONS 4
#define CONNECTION_RING 8192
static struct { uint16_t port; uint8_t said; } listens[LISTENS];
static struct {
	uint16_t id, port;
	uint8_t told, gone, closing; // (OPENED given to the program; closed by the PC; closed by the program: CLOSE after its bytes)
	uint32_t freed;              // (read since the PC was last told it may send that much again)
	ring_t in, out;
} connections[CONNECTIONS];
static uint8_t* connectionMemory = NULL;
static uint16_t refused[8]; // (connections there was no room for: CLOSE to say)
static uint32_t refusedCount = 0;

static int connectionOf( uint16_t id ) {
	for ( int i = 0; i < CONNECTIONS; ++i )
		if ( connections[i].id == id ) return i;
	return -1;
}

// a socket message for the link thread to send, if one is due: listens to say, refusals, credit, bytes, closes
static size_t socketFrame( uint8_t* frame, size_t payload ) {
	static int turn = 0;
	for ( int i = 0; i < LISTENS; ++i )
		if ( listens[i].port && !listens[i].said ) {
			listens[i].said = 1;
			const uint8_t m[5] = { LUCID_SOCKET_LISTEN, 0, 0, (uint8_t) listens[i].port, (uint8_t) ( listens[i].port >> 8 ) };
			memcpy( frame, m, 5 );
			return 5;
		}
	if ( refusedCount ) {
		const uint16_t id = refused[--refusedCount];
		const uint8_t m[3] = { LUCID_SOCKET_CLOSE, (uint8_t) id, (uint8_t) ( id >> 8 ) };
		memcpy( frame, m, 3 );
		return 3;
	}
	for ( int k = 0; k < CONNECTIONS; ++k ) {
		const int i = ( turn + k ) % CONNECTIONS;
		if ( !connections[i].id ) continue;
		const uint16_t id = connections[i].id;
		frame[1] = (uint8_t) id;
		frame[2] = (uint8_t) ( id >> 8 );
		const irq_mask_t old = irq_disable();
		const uint32_t freed = connections[i].freed;
		const int credit = freed && ( freed >= 1024 || !ringUsed( &connections[i].in ) );
		if ( credit ) connections[i].freed = 0;
		irq_restore( old );
		size_t n = 0;
		if ( credit ) {
			frame[0] = LUCID_SOCKET_CREDIT;
			for ( int b = 0; b < 4; ++b ) frame[3 + b] = (uint8_t) ( freed >> ( 8 * b ) );
			n = 7;
		} else if ( ringUsed( &connections[i].out ) && !connections[i].gone ) {
			frame[0] = LUCID_SOCKET_DATA;
			n = 3 + ringRead( &connections[i].out, frame + 3, payload - 3 );
		} else if ( connections[i].closing ) {
			frame[0] = LUCID_SOCKET_CLOSE;
			n = 3;
			const irq_mask_t again = irq_disable();
			connections[i].id = 0;
			irq_restore( again );
		}
		if ( n ) {
			turn = i + 1;
			return n;
		}
	}
	return 0;
}

// a socket message from the PC (in the link thread): a connection opened (taken, with all its ring as credit; or refused), its bytes, its end
static int onSocket( const uint8_t* data, size_t size ) {
	if ( size < 3 ) return 0;
	const uint16_t id = (uint16_t) ( data[1] | data[2] << 8 );
	const int i = connectionOf( id );
	switch ( data[0] ) {
		case LUCID_SOCKET_OPEN: {
			const int free = connectionMemory && size >= 5 && i < 0 ? connectionOf( 0 ) : -1;
			if ( free < 0 ) {
				if ( refusedCount < 8 ) refused[refusedCount++] = id;
				break;
			}
			const irq_mask_t old = irq_disable();
			connections[free].in.head = connections[free].in.tail = connections[free].out.head = connections[free].out.tail = 0;
			connections[free].port = (uint16_t) ( data[3] | data[4] << 8 );
			connections[free].told = connections[free].gone = connections[free].closing = 0;
			connections[free].freed = CONNECTION_RING - 1;
			connections[free].id = id;
			irq_restore( old );
		} break;
		case LUCID_SOCKET_DATA:
			if ( i < 0 || connections[i].closing ) break;
			if ( ringFree( &connections[i].in ) < size - 3 ) return 1; // (more than it was let send: it comes again)
			for ( size_t k = 3; k < size; ++k ) ringPush( &connections[i].in, data[k] );
			break;
		case LUCID_SOCKET_CLOSE:
			if ( i >= 0 ) connections[i].gone = 1;
			break;
	}
	return 0;
}

int lucid_listen( uint16_t port ) {
	if ( !running || !port ) return -1;
	if ( !connectionMemory ) {
		uint8_t* memory = malloc( CONNECTIONS * 2 * CONNECTION_RING );
		if ( !memory ) return -1;
		for ( int i = 0; i < CONNECTIONS; ++i ) {
			connections[i].in = (ring_t) { memory + ( 2 * i ) * CONNECTION_RING, CONNECTION_RING, 0, 0 };
			connections[i].out = (ring_t) { memory + ( 2 * i + 1 ) * CONNECTION_RING, CONNECTION_RING, 0, 0 };
		}
		connectionMemory = memory;
	}
	for ( int i = 0; i < LISTENS; ++i )
		if ( listens[i].port == port ) return 0;
	for ( int i = 0; i < LISTENS; ++i )
		if ( !listens[i].port ) {
			listens[i].said = 0;
			listens[i].port = port;
			return 0;
		}
	return -1;
}

int lucid_socket_next( int* connection, uint16_t* port ) {
	static int turn = 0;
	for ( int k = 0; k < CONNECTIONS; ++k ) {
		const int i = ( turn + k ) % CONNECTIONS;
		if ( !connections[i].id ) continue;
		int kind = 0;
		const irq_mask_t old = irq_disable();
		if ( !connections[i].told ) kind = LUCID_SOCKET_OPENED;
		else if ( ringUsed( &connections[i].in ) ) kind = LUCID_SOCKET_READABLE;
		else if ( connections[i].gone ) {
			// (closed by the program too: it knows; else it is told)
			kind = connections[i].closing ? 0 : LUCID_SOCKET_CLOSED;
			*connection = connections[i].id;
			connections[i].id = 0;
		}
		connections[i].told = 1;
		irq_restore( old );
		if ( !kind ) continue;
		if ( kind != LUCID_SOCKET_CLOSED ) *connection = connections[i].id;
		if ( port ) *port = connections[i].port;
		turn = i + 1;
		return kind;
	}
	return 0;
}

size_t lucid_socket_read( int connection, void* data, size_t size ) {
	const int i = connection > 0 ? connectionOf( (uint16_t) connection ) : -1;
	if ( i < 0 ) return 0;
	const size_t n = ringRead( &connections[i].in, data, size );
	const irq_mask_t old = irq_disable();
	connections[i].freed += (uint32_t) n;
	irq_restore( old );
	return n;
}

long lucid_socket_write( int connection, const void* data, size_t size ) {
	const int i = connection > 0 ? connectionOf( (uint16_t) connection ) : -1;
	if ( i < 0 || connections[i].gone || connections[i].closing ) return -1;
	size_t n = 0;
	while ( n < size && ringPush( &connections[i].out, ( (const uint8_t*) data )[n] ) ) ++n;
	return (long) n;
}

void lucid_socket_close( int connection ) {
	const int i = connection > 0 ? connectionOf( (uint16_t) connection ) : -1;
	if ( i >= 0 ) connections[i].closing = 1;
}

// a shot of what is displayed, a frame at a time
static struct { int active; uint32_t width, height, stride, words, gap, sof[2], interlaced, at, total; uint8_t header[8]; } shot;
// (packed: its rows in blocks, each packed apart; the PC said it can unpack them, and there was the memory for it)
#define SHOT_BLOCK 16384
static struct {
	uint8_t method, *raw, *block;
	uint16_t* table;
	uint32_t blockAt, blockSize;
} shotPack;
static volatile uint8_t shotPacking = 0;

static int onReceive( void* user, uint8_t channel, uint8_t flags, const uint8_t* data, size_t size ) {
	switch ( channel ) {
		case LUCID_CHANNEL_CONSOLE:
			if ( ringFree( &consoleIn ) < size ) return 1; // (not now: it comes again)
			for ( size_t i = 0; i < size; ++i ) ringPush( &consoleIn, data[i] );
			break;
		case LUCID_CHANNEL_GDB:
			if ( size == 0 ) { ++gdbGone; break; }
			if ( ringFree( &gdbIn ) < size ) return 1;
			for ( size_t i = 0; i < size; ++i ) ringPush( &gdbIn, data[i] );
			// (a packet or 0x03 while the program runs: GDB wants it stopped, by the link thread once its turn is over; a lone ack is not one)
			if ( !polled && ( memchr( data, '$', size ) || memchr( data, 0x03, size ) ) ) breakAsked = 1;
			break;
		case LUCID_CHANNEL_FILE: {
			if ( file.state != 2 ) break;
			size_t at = 0;
			while ( file.replyHeadSize < 8 && at < size ) file.replyHead[file.replyHeadSize++] = data[at++];
			for ( ; at < size; ++at ) if ( file.got < file.sinkSize ) file.sink[file.got++] = data[at];
			if ( flags & LUCID_END ) {
				const uint32_t id = (uint32_t) file.replyHead[0] | file.replyHead[1] << 8 | file.replyHead[2] << 16 | (uint32_t) file.replyHead[3] << 24;
				if ( file.replyHeadSize == 8 && id == file.id ) {
					file.result = (int32_t) ( file.replyHead[4] | file.replyHead[5] << 8 | file.replyHead[6] << 16 | (uint32_t) file.replyHead[7] << 24 );
					file.state = 3;
					if ( !polled ) sem_signal( &fileDone );
				} else {
					file.replyHeadSize = 0; // (another's: not the one waited for)
					file.got = 0;
				}
			}
		} break;
		case LUCID_CHANNEL_SOCKET: return onSocket( data, size );
		case LUCID_CHANNEL_MEMORY: {
			// (a write: its address first, then its bytes over as many frames as it takes; answered once it is all here)
			if ( memory.due ) return 1; // (one at a time: it comes again)
			size_t at = 0;
			if ( !memory.open ) {
				if ( size < 4 ) break;
				memory.address = memory.at = (uint32_t) data[0] | data[1] << 8 | data[2] << 16 | (uint32_t) data[3] << 24;
				memory.status = 0;
				memory.open = 1;
				at = 4;
			}
			uint8_t* to = memoryAt( memory.at, (uint32_t) ( size - at ), 1 );
			if ( to ) memcpy( to, data + at, size - at );
			else memory.status = -1;
			memory.at += (uint32_t) ( size - at );
			if ( flags & LUCID_END ) {
				memory.open = memory.read = 0;
				answerMemory();
			}
		} break;
		case LUCID_CHANNEL_CONTROL:
			if ( size < 1 ) break;
			switch ( data[0] ) {
				case LUCID_CONTROL_REBOOT: arch_reboot();
				case LUCID_CONTROL_EXIT: exitAsked = 1; break;
				case LUCID_CONTROL_SHOT:
					shotPacking = size >= 3 ? data[2] : 0;
					shotAsked = 1;
					break;
				case LUCID_CONTROL_PEEK:
					if ( size < 9 || memory.due ) break;
					memory.address = (uint32_t) data[1] | data[2] << 8 | data[3] << 16 | (uint32_t) data[4] << 24;
					memory.size = (uint32_t) data[5] | data[6] << 8 | data[7] << 16 | (uint32_t) data[8] << 24;
					memory.read = 1;
					answerMemory();
					break;
				case LUCID_CONTROL_PROFILE:
					if ( size >= 5 ) profileAsked = (uint32_t) data[1] | data[2] << 8 | data[3] << 16 | (uint32_t) data[4] << 24;
					break;
				case LUCID_CONTROL_PING:
					if ( size >= 5 ) {
						uint8_t pong[5] = { LUCID_CONTROL_PONG, data[1], data[2], data[3], data[4] };
						lucid_link_send( &link_, LUCID_CHANNEL_CONTROL, LUCID_END, pong, 5, (uint32_t) timer_ms_gettime64() );
					}
					break;
			}
			break;
		default: break;
	}
	return 0;
}

static void onSession( void* user, const lucid_hello* peer ) {
	// (on the network, the PC is where this HELLO came from)
	if ( viaNet ) net_adopt();
	// (the PC started again: a request in flight is gone, and so is a shot)
	if ( file.state == 2 ) file.state = 1, file.at = 0, file.replyHeadSize = 0, file.got = 0;
	shot.active = 0;
	// (its ports said again; its connections gone)
	for ( int i = 0; i < LISTENS; ++i ) listens[i].said = 0;
	for ( int i = 0; i < CONNECTIONS; ++i ) connections[i].gone = 1;
	refusedCount = 0;
}

static uint32_t session = 0;
static void startLink( uint32_t now ) {
	static const lucid_callbacks callbacks = { NULL, onWrite, onReceive, onSession };
	lucid_hello self;
	memset( &self, 0, sizeof( self ) );
	self.role = LUCID_ROLE_PROGRAM;
	self.session = session ^= (uint32_t) timer_us_gettime64() * 2654435761u;
	memcpy( self.name, programName, strnlen( programName, sizeof( self.name ) - 1 ) );
	lucid_link_init( &link_, &callbacks, &self, 250, now );
}

static void put32( uint8_t* p, uint32_t v ) { p[0] = (uint8_t) v; p[1] = (uint8_t) ( v >> 8 ); p[2] = (uint8_t) ( v >> 16 ); p[3] = (uint8_t) ( v >> 24 ); }

// the displayed framebuffer, from the display's registers (its address, size, depth, interlace)
static void startShot( void ) {
	const uint32_t ctrl = *(volatile uint32_t*) 0xA05F8044, size = *(volatile uint32_t*) 0xA05F805C;
	const uint32_t depth = ( ctrl >> 2 ) & 3;
	shot.words = ( size & 0x3FF ) + 1;
	shot.gap = ( ( size >> 20 ) & 0x3FF ) - 1;
	shot.interlaced = ( *(volatile uint32_t*) 0xA05F80D0 >> 4 ) & 1;
	shot.sof[0] = *(volatile uint32_t*) 0xA05F8050 & 0x7FFFFF;
	shot.sof[1] = *(volatile uint32_t*) 0xA05F8054 & 0x7FFFFF;
	shot.stride = shot.words * 4;
	shot.height = ( ( ( size >> 10 ) & 0x3FF ) + 1 ) * ( shot.interlaced ? 2 : 1 );
	const uint32_t bytesPerPixel = depth == 2 ? 3 : depth == 3 ? 4 : 2;
	shot.width = shot.stride / bytesPerPixel;
	const uint8_t format = depth == 0 ? LUCID_SHOT_RGB555 : depth == 1 ? LUCID_SHOT_RGB565 : depth == 2 ? LUCID_SHOT_RGB888 : LUCID_SHOT_XRGB8888;
	const uint8_t header[8] = { (uint8_t) shot.width, (uint8_t) ( shot.width >> 8 ), (uint8_t) shot.height, (uint8_t) ( shot.height >> 8 ),
		(uint8_t) shot.stride, (uint8_t) ( shot.stride >> 8 ), format, 0 };
	memcpy( shot.header, header, 8 );
	shot.at = 0;
	shot.total = 8 + shot.stride * shot.height;
	shot.active = 1;
	// (its buffers had once, and kept: not when GDB has the program stopped, as its heap may be anyone's then)
	shotPack.method = 0;
	shotPack.blockAt = shotPack.blockSize = 0;
	if ( !( shotPacking & ( 1u << LUCID_PACK_LZ4 ) ) || ( !shotPack.raw && polled ) ) return;
	if ( !shotPack.raw ) {
		shotPack.raw = malloc( SHOT_BLOCK );
		shotPack.block = malloc( 8 + SHOT_BLOCK );
		shotPack.table = malloc( LUCID_PACK_TABLE * sizeof( uint16_t ) );
		if ( !shotPack.raw || !shotPack.block || !shotPack.table ) {
			free( shotPack.raw );
			free( shotPack.block );
			free( shotPack.table );
			shotPack.raw = shotPack.block = NULL;
			shotPack.table = NULL;
			return;
		}
	}
	shotPack.method = LUCID_PACK_LZ4;
	shot.header[7] = LUCID_PACK_LZ4;
}

// a frame's worth of the shot: its header, then its rows (a frame line from its field, through the 32-bit area)
static size_t shotRaw( uint8_t* out, size_t max ) {
	size_t n = 0;
	while ( n < max && shot.at < shot.total ) {
		if ( shot.at < 8 ) { out[n++] = shot.header[shot.at++]; continue; }
		const uint32_t i = shot.at - 8, y = i / shot.stride, x = i % shot.stride;
		const uint32_t field = shot.interlaced ? y & 1 : 0, line = shot.interlaced ? y >> 1 : y;
		const uint32_t address = 0xA5000000u + shot.sof[field] + line * ( shot.words + shot.gap ) * 4 + x;
		const uint32_t k = ( shot.stride - x ) < ( max - n ) ? shot.stride - x : (uint32_t) ( max - n );
		for ( uint32_t j = 0; j < k; j += 4 ) {
			const uint32_t word = *(volatile uint32_t*) ( ( address + j ) & ~3u );
			for ( uint32_t b = 0; b < 4 && j + b < k; ++b ) out[n + j + b] = (uint8_t) ( word >> ( 8 * b ) );
		}
		n += k;
		shot.at += k;
	}
	return n;
}

// the shot as it goes: as it is, or its header, then its rows a block at a time (u32 bytes, u32 packed, 0: as they are; then those)
static size_t shotBytes( uint8_t* out, size_t max ) {
	if ( !shotPack.method ) return shotRaw( out, max );
	size_t n = 0;
	while ( n < max ) {
		if ( shotPack.blockAt == shotPack.blockSize ) {
			if ( shot.at >= shot.total ) break;
			shotPack.blockAt = 0;
			if ( shot.at < 8 ) {
				shotPack.blockSize = (uint32_t) shotRaw( shotPack.block, 8 );
				continue;
			}
			const uint32_t raw = (uint32_t) shotRaw( shotPack.raw, SHOT_BLOCK );
			uint32_t packed = (uint32_t) lucid_pack_lz4( shotPack.raw, raw, shotPack.block + 8, SHOT_BLOCK, shotPack.table );
			if ( !packed || packed >= raw ) {
				memcpy( shotPack.block + 8, shotPack.raw, raw );
				packed = 0;
			}
			for ( int b = 0; b < 4; ++b ) {
				shotPack.block[b] = (uint8_t) ( raw >> ( 8 * b ) );
				shotPack.block[4 + b] = (uint8_t) ( packed >> ( 8 * b ) );
			}
			shotPack.blockSize = 8 + ( packed ? packed : raw );
		}
		while ( n < max && shotPack.blockAt < shotPack.blockSize ) out[n++] = shotPack.block[shotPack.blockAt++];
	}
	return n;
}

// (all of it gone)
static int shotDone( void ) { return shot.at >= shot.total && shotPack.blockAt == shotPack.blockSize; }

// what waits to go, a frame from each in turn while the window has room
static void pump( uint32_t now ) {
	static uint8_t frame[LUCID_MAX_PAYLOAD];
	static int turn = 0;
	if ( !lucid_link_ready( &link_ ) ) return;
	const size_t payload = lucid_link_payload( &link_ );
	for ( int idle = 0; idle < 8 && lucid_link_space( &link_ ); ) {
		size_t n = 0;
		uint8_t channel = 0, flags = LUCID_END;
		switch ( turn = ( turn + 1 ) % 8 ) {
			case 0: n = ringRead( &logRing, frame, payload ); channel = LUCID_CHANNEL_LOG; break;
			case 1: n = ringRead( &consoleOut, frame, payload ); channel = LUCID_CHANNEL_CONSOLE; break;
			case 2: n = ringRead( &gdbOut, frame, payload ); channel = LUCID_CHANNEL_GDB; break;
			case 3:
				if ( file.state != 1 ) break;
				channel = LUCID_CHANNEL_FILE;
				while ( n < payload && file.at < file.headSize + file.dataSize ) {
					frame[n++] = file.at < file.headSize ? file.head[file.at] : file.data[file.at - file.headSize];
					++file.at;
				}
				if ( file.at < file.headSize + file.dataSize ) flags = 0;
				else file.state = 2;
				break;
			case 4:
				if ( !shot.active ) break;
				channel = LUCID_CHANNEL_SHOT;
				n = shotBytes( frame, payload );
				if ( !shotDone() ) flags = 0;
				else shot.active = 0;
				break;
			case 5:
				channel = LUCID_CHANNEL_PROFILE;
				while ( n + 4 <= payload && sampleTail != sampleHead ) {
					const uint32_t pc = samples[sampleTail];
					for ( int b = 0; b < 4; ++b ) frame[n++] = (uint8_t) ( pc >> ( 8 * b ) );
					sampleTail = ( sampleTail + 1 ) & ( SAMPLES - 1 );
				}
				// (stopped, and all of it sent: how many there were)
				if ( !n && profileEnding ) {
					const uint32_t counts[2] = { sampled, sampleLost };
					channel = LUCID_CHANNEL_CONTROL;
					frame[n++] = LUCID_CONTROL_PROFILED;
					for ( int k = 0; k < 2; ++k )
						for ( int b = 0; b < 4; ++b ) frame[n++] = (uint8_t) ( counts[k] >> ( 8 * b ) );
					profileEnding = 0;
				}
				break;
			case 6:
				// (a memory answer: its head, then a read's bytes)
				if ( !memory.due ) break;
				channel = LUCID_CHANNEL_MEMORY;
				while ( n < payload && memory.sent < 8 + memory.size ) {
					frame[n++] = memory.sent < 8 ? memory.head[memory.sent] : memory.bytes[memory.sent - 8];
					++memory.sent;
				}
				if ( memory.sent < 8 + memory.size ) flags = 0;
				else memory.due = 0;
				break;
			case 7:
				channel = LUCID_CHANNEL_SOCKET;
				n = socketFrame( frame, payload );
				break;
		}
		if ( n == 0 ) { ++idle; continue; }
		idle = 0;
		lucid_link_send( &link_, channel, flags, frame, n, now );
	}
}

// a datagram from the network: a frame, whole
static uint32_t datagramNow = 0;
static void onDatagram( const uint8_t* data, size_t size ) { lucid_link_input( &link_, data, size, datagramNow ); }

// (KallistiOS's receiving thread, or GDB's polling: a frame's bytes into the ring the link reads; none of it if it doesn't fit)
static void onNetBytes( const uint8_t* data, size_t size ) {
	const irq_mask_t old = irq_disable();
	ringWriteAll( &rx, data, size );
	irq_restore( old );
}

// (interrupts off: what has come, taken in)
static void pollPort( void ) {
	if ( !viaNet ) drainFifo();
	else if ( viaNet == 2 && net_kos_poll ) net_kos_poll();
}

// one turn of the link (the link thread's, or GDB's with interrupts off)
static void service( uint32_t now ) {
	uint8_t chunk[128];
	size_t n;
	busy = 1;
	while ( ( n = ringRead( &rx, chunk, sizeof( chunk ) ) ) ) lucid_link_input( &link_, chunk, n, now );
	if ( viaNet == 1 ) {
		datagramNow = now;
		net_poll( now, onDatagram );
		// (the program's own networking took the adapter: lucid's datagrams through its driver from now on)
		if ( !net_alive() && net_kos_start && net_kos_start( onNetBytes ) == 0 ) viaNet = 2;
	}
	lucid_link_poll( &link_, now );
	if ( shotAsked && !shot.active ) { shotAsked = 0; startShot(); }
	pump( now );
	busy = 0;
}

static void* linkThread( void* p ) {
	while ( running ) {
		lastNow = (uint32_t) timer_ms_gettime64();
		service( lastNow );
		// (GDB's stub, installed by the first: from then on a crash waits for GDB, as it does after the program's own gdb_init)
		if ( profileAsked != 0xFFFFFFFFu ) {
			const uint32_t rate = profileAsked;
			profileAsked = 0xFFFFFFFFu;
			profile( rate );
		}
		if ( breakAsked ) {
			breakAsked = 0;
			if ( gdbSeen ) gdb_breakpoint();
			else gdb_init();
		}
		// (asked to stop with no handler: ended from here)
		if ( exitAsked && !exitHandler ) exit( 0 );
		thd_sleep( 1 );
	}
	return NULL;
}

// a millisecond clock for when interrupts are off (GDB has the program stopped): turns of the polled loop, counted against the timer at
// the start
static uint32_t turnsPerMs = 1000, polledTurns = 0;
static uint32_t polledNow( void ) {
	if ( ++polledTurns >= turnsPerMs ) { polledTurns = 0; ++polledMs; }
	return polledMs;
}

// GDB's packets, from its stub's exception handler: the link run here
static int gdbPacket( const uint8_t* in, size_t inSize, uint8_t* out, size_t outSize ) {
	gdbSeen = 1;
	if ( !inSize && !out ) return 0; // (its stub asking whether it is there)
	polled = 1;
	polledMs = lastNow; // (the link's times go on from where they were)
	// (the link thread stopped in the middle of the link: a new session)
	if ( busy ) { startLink( polledMs ); busy = 0; }
	for ( size_t i = 0; i < inSize; ) {
		if ( ringPush( &gdbOut, in[i] ) ) { ++i; continue; }
		pollPort();
		service( polledNow() );
	}
	size_t n = 0;
	if ( out && outSize ) {
		// (until the debugger says something, or goes away: none then)
		const uint32_t gone = gdbGone;
		while ( !ringUsed( &gdbIn ) && gdbGone == gone ) {
			pollPort();
			service( polledNow() );
		}
		n = ringRead( &gdbIn, out, outSize );
	} else {
		// (what was given, sent before the program goes on)
		while ( ringUsed( &gdbOut ) ) {
			pollPort();
			service( polledNow() );
		}
	}
	polled = 0;
	return (int) n;
}

static int32_t fileRequest( uint8_t command, const void* args, size_t argsSize, const void* data, size_t dataSize, void* sink, size_t sinkSize ) {
	if ( irq_inside_int() || !running ) return -1;
	static uint32_t id = 0;
	mutex_lock( &fileMutex );
	put32( file.head, ++id );
	file.head[4] = command;
	memcpy( file.head + 5, args, argsSize );
	file.id = id;
	file.headSize = 5 + argsSize;
	file.data = (const uint8_t*) data;
	file.dataSize = dataSize;
	file.at = 0;
	file.sink = (uint8_t*) sink;
	file.sinkSize = sink ? sinkSize : 0;
	file.got = 0;
	file.replyHeadSize = 0;
	file.result = -1;
	__asm__ volatile( "" ::: "memory" ); // (all of it, before the link thread can see it is there)
	file.state = 1;
	// (no PC: given up after a while rather than holding the program)
	const int answered = sem_wait_timed( &fileDone, 10000 ) == 0 && file.state == 3;
	const int32_t result = answered ? file.result : -1;
	file.state = 0;
	mutex_unlock( &fileMutex );
	return result;
}

static int32_t pathRequest( uint8_t command, const void* args, size_t argsSize, const char* path, void* sink, size_t sinkSize ) {
	return fileRequest( command, args, argsSize, path, strlen( path ) + 1, sink, sinkSize );
}

static void putStat( dcload_stat_t* out, const uint8_t* w8 ) {
	int32_t w[LUCID_STAT_WORDS];
	for ( int i = 0; i < LUCID_STAT_WORDS; ++i ) w[i] = (int32_t) ( w8[4 * i] | w8[4 * i + 1] << 8 | w8[4 * i + 2] << 16 | (uint32_t) w8[4 * i + 3] << 24 );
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

// dcload's syscalls, through the link
static int transport( dcload_cmd_t command, void* p1, void* p2, void* p3 ) {
	uint8_t args[16];
	static uint8_t words[4 * LUCID_STAT_WORDS];
	switch ( command ) {
		case DCLOAD_WRITE: {
			const int handle = (int) p1;
			if ( handle == 1 || handle == 2 ) {
				// (output: queued; a full queue waits a little in a thread, and drops it in an interrupt)
				const uint8_t* text = (const uint8_t*) p2;
				const size_t size = (size_t) p3;
				for ( int tries = 0; !ringWriteAll( &logRing, text, size ) && tries < 50 && !irq_inside_int() && running && lucid_link_ready( &link_ ); ++tries ) thd_sleep( 2 );
				return (int) size;
			}
			put32( args, (uint32_t) handle );
			return fileRequest( DCLOAD_WRITE, args, 4, p2, (size_t) p3, NULL, 0 );
		}
		case DCLOAD_READ:
			put32( args, (uint32_t) (int) p1 );
			put32( args + 4, (uint32_t) (size_t) p3 );
			return fileRequest( DCLOAD_READ, args, 8, NULL, 0, p2, (size_t) p3 );
		case DCLOAD_OPEN:
			put32( args, (uint32_t) (int) p2 );
			put32( args + 4, (uint32_t) (int) p3 );
			return pathRequest( DCLOAD_OPEN, args, 8, (const char*) p1, NULL, 0 );
		case DCLOAD_CLOSE:
		case DCLOAD_CLOSEDIR:
		case DCLOAD_REWINDDIR:
			put32( args, (uint32_t) (int) p1 );
			return fileRequest( (uint8_t) command, args, 4, NULL, 0, NULL, 0 );
		case DCLOAD_CREAT:
		case DCLOAD_CHMOD:
			put32( args, (uint32_t) (int) p2 );
			return pathRequest( (uint8_t) command, args, 4, (const char*) p1, NULL, 0 );
		case DCLOAD_LINK: {
			static char both[512];
			const size_t a = strlen( (const char*) p1 ) + 1, b = strlen( (const char*) p2 ) + 1;
			if ( a + b > sizeof( both ) ) return -1;
			memcpy( both, p1, a );
			memcpy( both + a, p2, b );
			return fileRequest( DCLOAD_LINK, NULL, 0, both, a + b, NULL, 0 );
		}
		case DCLOAD_UNLINK:
		case DCLOAD_CHDIR:
		case DCLOAD_OPENDIR: return pathRequest( (uint8_t) command, NULL, 0, (const char*) p1, NULL, 0 );
		case DCLOAD_LSEEK:
			put32( args, (uint32_t) (int) p1 );
			put32( args + 4, (uint32_t) (int) p2 );
			put32( args + 8, (uint32_t) (int) p3 );
			return fileRequest( DCLOAD_LSEEK, args, 12, NULL, 0, NULL, 0 );
		case DCLOAD_FSTAT: {
			put32( args, (uint32_t) (int) p1 );
			const int32_t r = fileRequest( DCLOAD_FSTAT, args, 4, NULL, 0, words, sizeof( words ) );
			if ( r == 0 && file.got == sizeof( words ) ) putStat( (dcload_stat_t*) p2, words );
			return r;
		}
		case DCLOAD_STAT: {
			const int32_t r = pathRequest( DCLOAD_STAT, NULL, 0, (const char*) p1, words, sizeof( words ) );
			if ( r == 0 && file.got == sizeof( words ) ) putStat( (dcload_stat_t*) p2, words );
			return r;
		}
		case DCLOAD_TIME: return fileRequest( DCLOAD_TIME, NULL, 0, NULL, 0, NULL, 0 );
		case DCLOAD_UTIME: {
			const int64_t* times = (const int64_t*) p2;
			put32( args, times ? 1 : 0 );
			put32( args + 4, times ? (uint32_t) times[0] : 0 );
			put32( args + 8, times ? (uint32_t) times[1] : 0 );
			return pathRequest( DCLOAD_UTIME, args, 12, (const char*) p1, NULL, 0 );
		}
		case DCLOAD_READDIR: {
			static union { struct dirent d; uint8_t room[sizeof( struct dirent ) + 256]; } entry;
			put32( args, (uint32_t) (int) p1 );
			memset( &entry, 0, sizeof( entry ) );
			const int32_t r = fileRequest( DCLOAD_READDIR, args, 4, NULL, 0, entry.d.d_name, 255 );
			if ( r != 1 ) return 0;
			entry.d.d_name[file.got] = 0;
			return (int) (uintptr_t) &entry.d;
		}
		case DCLOAD_GDBPACKET: return gdbPacket( (const uint8_t*) p1, (size_t) p2 >> 16, (uint8_t*) p3, (size_t) p2 & 0xFFFF );
		case DCLOAD_ASSIGNWRKMEM: return p1 ? -1 : 0;
		default: return -1;
	}
}

// dcload's magic, and lucid's after its syscall
int lucid_present( void ) {
	const volatile uint32_t* p = (const volatile uint32_t*) 0x8c004000;
	return p[1] == 0xdeadbeef && p[3] == ( 'L' | 'U' << 8 | 'C' << 16 | (uint32_t) 'D' << 24 );
}

int lucid_init( const char* name ) {
	if ( running ) return 0;
	if ( !lucid_present() ) return -1;
	// (the stub on the network: the serial port has no PC on it; the stub keeps the link, and answers dcload's calls for the program. An
	// older stub's +16 is an instruction, never LUCID_VIA_NET)
	// (the stub on the network: its driver's state carried on, if the adapter is still as it left it; an older stub's +16 is an instruction,
	// never LUCID_VIA_NET)
	const volatile uint32_t* header = (const volatile uint32_t*) 0x8c004000;
	viaNet = header[4] == LUCID_VIA_NET;
	if ( viaNet && net_attach( (lucid_net*) header[5], (uint32_t) timer_ms_gettime64() ) != 0 ) {
		// (the program's own networking has the adapter already: through its driver)
		if ( !net_kos_start || net_kos_start( onNetBytes ) != 0 ) return -1;
		viaNet = 2;
	}
	strncpy( programName, name ? name : "program", sizeof( programName ) - 1 );
	sem_init( &fileDone, 0 );
	// (the polled clock: how often its loop goes round in 10 ms)
	const uint64_t from = timer_ms_gettime64();
	uint32_t turns = 0;
	while ( timer_ms_gettime64() - from < 10 ) { (void) SCIF_FDR; ++turns; }
	turnsPerMs = turns / 10 ? turns / 10 : 1;

	const irq_mask_t old = irq_disable();
	if ( viaNet ) goto started;
	scif_start( SCIF_BRR ); // (at the stub's divider: the baud is its disc's)
	SCIF_FCR = 0x80; // (receive interrupt at 8 bytes, or when what came waits; transmit at 8 left)
	irq_set_handler( EXC_SCIF_RXI, onReceiveIrq, NULL );
	irq_set_handler( EXC_SCIF_ERI, onReceiveIrq, NULL );
	irq_set_handler( EXC_SCIF_BRI, onReceiveIrq, NULL );
	irq_set_handler( EXC_SCIF_TXI, onTransmitIrq, NULL );
	irq_set_priority( IRQ_SRC_SCIF, 14 );
	SCIF_SCR = (uint16_t) ( SCIF_SCR | 0x40 | 0x08 ); // (receive and receive-error interrupts)
started:
	irq_restore( old );

	startLink( (uint32_t) timer_ms_gettime64() );
	running = 1;
	dcload_syscall_set( transport );
	thread = thd_create( false, linkThread, NULL );
	if ( thread ) thd_set_prio( thread, PRIO_DEFAULT - 1 );
	atexit( lucid_shutdown );
	return thread ? 0 : -1;
}

void lucid_shutdown( void ) {
	if ( !running ) return;
	// (what is queued, out first: a little while)
	for ( int i = 0; i < 100 && ( ringUsed( &logRing ) || !lucid_link_idle( &link_ ) || ringUsed( &tx ) ) && lucid_link_ready( &link_ ); ++i ) thd_sleep( 5 );
	running = 0;
	if ( profiling ) {
		timer_disable_ints( TMU1 );
		timer_stop( TMU1 );
		irq_set_handler( EXC_TMU1_TUNI1, NULL, NULL );
		profiling = 0;
	}
	if ( thread && thd_get_current() != thread ) thd_join( thread, NULL ); // (ended from the link thread itself: it is going)
	thread = NULL;
	dcload_syscall_set( NULL );
	if ( viaNet == 2 && net_kos_stop ) net_kos_stop();
	if ( viaNet ) return; // (the adapter as it is: the stub carries on with it, or starts it again)
	const irq_mask_t old = irq_disable();
	SCIF_SCR = (uint16_t) ( SCIF_SCR & ~( 0x80 | 0x40 | 0x08 ) );
	irq_set_priority( IRQ_SRC_SCIF, IRQ_PRIO_MASKED );
	irq_set_handler( EXC_SCIF_RXI, NULL, NULL );
	irq_set_handler( EXC_SCIF_ERI, NULL, NULL );
	irq_set_handler( EXC_SCIF_BRI, NULL, NULL );
	irq_set_handler( EXC_SCIF_TXI, NULL, NULL );
	irq_restore( old );
}

int lucid_connected( void ) { return running && lucid_link_ready( &link_ ); }

size_t lucid_console_read( char* line, size_t size ) {
	// (a whole line: up to its newline, which is not given)
	const irq_mask_t old = irq_disable();
	size_t n = 0;
	int found = 0;
	for ( uint32_t i = consoleIn.tail; i != consoleIn.head; i = ( i + 1 ) & ( consoleIn.size - 1 ) ) {
		if ( consoleIn.data[i] == '\n' ) { found = 1; break; }
		++n;
	}
	irq_restore( old );
	if ( !found ) return 0;
	size_t out = 0;
	for ( size_t i = 0; i <= n; ++i ) {
		const int b = ringPop( &consoleIn );
		if ( b != '\n' && b != '\r' && out + 1 < size ) line[out++] = (char) b;
	}
	if ( size ) line[out] = 0;
	return out ? out : 1;
}

void lucid_console_write( const char* text, size_t size ) {
	// (what fits, then the rest as the link takes it; with no PC, given up after a while)
	for ( int idle = 0; size && running && idle < 500; ) {
		const irq_mask_t old = irq_disable();
		size_t n = 0;
		while ( n < size && ringPush( &consoleOut, (uint8_t) text[n] ) ) ++n;
		irq_restore( old );
		text += n;
		size -= n;
		if ( size ) { thd_sleep( 2 ); idle = n ? 0 : idle + 1; }
	}
}

void lucid_on_exit( void ( *handler )( void ) ) { exitHandler = handler; }

void lucid_poll( void ) {
	if ( exitAsked && exitHandler ) {
		exitAsked = 0;
		exitHandler();
	}
}
