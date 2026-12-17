#include <lucid/core.h>

// IEEE 802.3, reflected (0xEDB88320), as zlib
static uint32_t table[256];
static int tabled = 0;
const uint32_t* lucid_crc32_table = table;

static void makeTable( void ) {
	for ( uint32_t i = 0; i < 256; ++i ) {
		uint32_t c = i;
		for ( int k = 0; k < 8; ++k ) c = c & 1 ? 0xEDB88320u ^ ( c >> 1 ) : c >> 1;
		table[i] = c;
	}
	tabled = 1;
}

uint32_t lucid_crc32( uint32_t crc, const void* data, size_t size ) {
	if ( !tabled ) makeTable();
	const uint8_t* p = (const uint8_t*) data;
	crc = ~crc;
	while ( size-- ) crc = table[( crc ^ *p++ ) & 0xFF] ^ ( crc >> 8 );
	return ~crc;
}

size_t lucid_cobs_encode( const uint8_t* in, size_t size, uint8_t* out ) {
	size_t code_at = 0, o = 1;
	uint8_t code = 1;
	for ( size_t i = 0; i < size; ++i ) {
		if ( in[i] ) {
			out[o++] = in[i];
			if ( ++code != 0xFF ) continue;
		}
		// (a zero, or a run of 254: its code, and the next run begins)
		out[code_at] = code;
		code_at = o++;
		code = 1;
	}
	out[code_at] = code;
	return o;
}

long lucid_cobs_decode( const uint8_t* in, size_t size, uint8_t* out ) {
	size_t i = 0, o = 0;
	while ( i < size ) {
		const uint8_t code = in[i++];
		if ( code == 0 ) return -1;
		for ( uint8_t k = 1; k < code; ++k ) {
			if ( i >= size || in[i] == 0 ) return -1;
			out[o++] = in[i++];
		}
		// (a run shorter than 254 stood for a zero, unless it was the last)
		if ( code != 0xFF && i < size ) out[o++] = 0;
	}
	return (long) o;
}
