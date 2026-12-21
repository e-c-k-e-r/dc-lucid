// lucid's link: frames over a byte stream (COBS, CRC32), delivered once and in order (sequence numbers, cumulative acks, a window of resends),
// and a session that starts again when either end does. Freestanding C: no allocation, no OS; the caller feeds it bytes and the time.
#pragma once

#include <stddef.h>
#include <stdint.h>

#ifdef __cplusplus
extern "C" {
#endif

#define LUCID_VERSION 1

// the largest payload a frame carries, and the frames a link keeps unacknowledged (both ends may say less: the smaller is used)
#ifndef LUCID_MAX_PAYLOAD
#define LUCID_MAX_PAYLOAD 1024
#endif
#ifndef LUCID_MAX_WINDOW
#define LUCID_MAX_WINDOW 8
#endif

#define LUCID_HEADER 10
#define LUCID_TRAILER 4
#define LUCID_MAX_FRAME ( LUCID_HEADER + LUCID_MAX_PAYLOAD + LUCID_TRAILER )
// a frame as sent: a delimiter, COBS (one more byte each 254), a delimiter
#define LUCID_MAX_ENCODED ( LUCID_MAX_FRAME + LUCID_MAX_FRAME / 254 + 3 )

enum { LUCID_DATA = 0, LUCID_ACK = 1, LUCID_HELLO = 2 };
enum { LUCID_END = 1, LUCID_REPLY = 2 };
enum { LUCID_ROLE_HOST = 1, LUCID_ROLE_PROGRAM = 2, LUCID_ROLE_STUB = 3 };
// how lucid's stub reaches the PC (its header says, at +16: 0 not yet)
enum { LUCID_VIA_SERIAL = 1, LUCID_VIA_NET = 2 };
// over UDP (a console's network adapter): each datagram one frame as encoded, delimiters and all, between these ports (the PC's, the
// console's)
#define LUCID_UDP_PC 7779
#define LUCID_UDP_CONSOLE 7780
enum {
	LUCID_CHANNEL_CONTROL = 0,
	LUCID_CHANNEL_LOG = 1,
	LUCID_CHANNEL_CONSOLE = 2,
	LUCID_CHANNEL_FILE = 3,
	LUCID_CHANNEL_UPLOAD = 4,
	LUCID_CHANNEL_SHOT = 5,
	LUCID_CHANNEL_GDB = 6,
	LUCID_CHANNEL_PROFILE = 7,
	LUCID_CHANNEL_MEMORY = 8,
	LUCID_CHANNEL_SOCKET = 9,
	LUCID_CHANNEL_USER = 16, // and on: a program's own
};

// IEEE CRC32 (zlib's): lucid_crc32( 0, data, size ), or continued from an earlier result
uint32_t lucid_crc32( uint32_t crc, const void* data, size_t size );
// (a byte at a time, on the register as it runs: start at 0xFFFFFFFF, the CRC is its complement at the end)
extern const uint32_t* lucid_crc32_table;
static inline uint32_t lucid_crc32_byte( uint32_t state, uint8_t b ) { return lucid_crc32_table[( state ^ b ) & 0xFF] ^ ( state >> 8 ); }

// COBS: `out` holds size + size / 254 + 1 bytes; no zero is written. Decoding: the size, or -1 for what no encoding makes
size_t lucid_cobs_encode( const uint8_t* in, size_t size, uint8_t* out );
long lucid_cobs_decode( const uint8_t* in, size_t size, uint8_t* out );

// who an end is (sent in its HELLO)
typedef struct lucid_hello {
	uint16_t version;
	uint16_t max_payload;
	uint8_t window;
	uint8_t role;
	uint32_t session; // another on each start: how a restart is told from a HELLO sent twice
	uint32_t capabilities;
	char name[32];
} lucid_hello;

typedef struct lucid_callbacks {
	void* user;
	// an encoded frame for the transport
	void ( *write )( void* user, const uint8_t* bytes, size_t size );
	// a DATA frame's payload, in order and once: 0 taken; anything else, not now (it is sent again later)
	int ( *receive )( void* user, uint8_t channel, uint8_t flags, const uint8_t* data, size_t size );
	// the peer started a session: what was in flight either way is gone
	void ( *session )( void* user, const lucid_hello* peer );
} lucid_callbacks;

// (its fields are the link's own; it is a struct so it can be static)
typedef struct lucid_link {
	lucid_callbacks callbacks;
	lucid_hello self, peer;
	int ready;
	uint32_t rto, hello_at, sent_at;
	uint16_t window, max_payload;
	// sending: [base, next) are unacknowledged, each kept until it is
	uint16_t tx_base, tx_next;
	uint8_t duplicates;
	// (after a resend: until all that was out then is acknowledged, duplicate acks are the copies')
	uint8_t recovering;
	uint16_t recover;
	struct {
		uint8_t channel, flags;
		uint16_t size;
		uint8_t data[LUCID_MAX_PAYLOAD];
	} slots[LUCID_MAX_WINDOW];
	// receiving
	uint16_t rx_expected;
	int ack_due;
	// (a frame is decoded and its CRC kept as its bytes come, so its end costs little: a byte stream from a FIFO of 16 is read in time)
	size_t rx_size;
	uint16_t rx_length;
	uint8_t rx_left, rx_code, rx_started, rx_bad;
	uint32_t rx_crc;
	uint8_t rx_frame[LUCID_MAX_FRAME];
	uint8_t tx_frame[LUCID_MAX_FRAME];
	uint8_t tx_encoded[LUCID_MAX_ENCODED];
	// what was dropped (bad CRC, length, version, COBS, overlong), and how often the window was sent again (timeouts, duplicate acks)
	uint32_t errors, timeouts, fastResends;
} lucid_link;

// `self.session` should differ on every start (a counter kept somewhere, or a timer's value); `rto`: milliseconds before frames are sent again
void lucid_link_init( lucid_link* link, const lucid_callbacks* callbacks, const lucid_hello* self, uint32_t rto, uint32_t now );
// bytes from the transport, as they come
void lucid_link_input( lucid_link* link, const uint8_t* bytes, size_t size, uint32_t now );
// resends, HELLOs until there is a session, acks not yet sent: call it often
void lucid_link_poll( lucid_link* link, uint32_t now );
// a payload on a channel (LUCID_END on a message's last): 0 sent; -1 no session, no room in the window, or too big
int lucid_link_send( lucid_link* link, uint8_t channel, uint8_t flags, const void* data, size_t size, uint32_t now );

static inline int lucid_link_ready( const lucid_link* link ) { return link->ready; }
static inline uint16_t lucid_link_payload( const lucid_link* link ) { return link->max_payload; }
// frames that can be sent now, and whether all that was sent was acknowledged
static inline size_t lucid_link_space( const lucid_link* link ) { return link->ready ? (size_t) ( link->window - (uint16_t) ( link->tx_next - link->tx_base ) ) : 0; }
static inline int lucid_link_idle( const lucid_link* link ) { return link->tx_next == link->tx_base; }

#ifdef __cplusplus
}
#endif
