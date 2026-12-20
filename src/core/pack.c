// LZ4's block format, greedily (pack.h): at each position, the last one whose 4 bytes hashed the same, if they are the same, matched as far
// as it goes. As the format has it: the last match ends 5 bytes or more before the end, and starts 12 or more before it
#include <lucid/pack.h>

static uint32_t read32( const uint8_t* p ) { return (uint32_t) p[0] | (uint32_t) p[1] << 8 | (uint32_t) p[2] << 16 | (uint32_t) p[3] << 24; }

static uint32_t hash( uint32_t v ) { return ( v * 2654435761u ) >> 20; } // (12 bits: LUCID_PACK_TABLE)

// a count of 15 or more: the rest of it in 255s and what is left
static uint8_t* putCount( uint8_t* op, size_t n ) {
	for ( n -= 15; n >= 255; n -= 255 ) *op++ = 255;
	*op++ = (uint8_t) n;
	return op;
}

size_t lucid_pack_lz4( const uint8_t* in, size_t size, uint8_t* out, size_t max, uint16_t table[LUCID_PACK_TABLE] ) {
	if ( size > 65536 ) return 0;
	for ( size_t i = 0; i < LUCID_PACK_TABLE; ++i ) table[i] = 0;
	uint8_t* op = out;
	uint8_t* const end = out + max;
	size_t anchor = 0, i = 0;
	while ( size >= 13 && i + 12 <= size ) {
		const uint32_t h = hash( read32( in + i ) );
		const size_t candidate = table[h];
		table[h] = (uint16_t) i;
		if ( candidate >= i || read32( in + candidate ) != read32( in + i ) ) {
			++i;
			continue;
		}
		size_t length = 4;
		while ( i + length + 5 < size && in[candidate + length] == in[i + length] ) ++length;
		const size_t literals = i - anchor, extra = length - 4;
		// (the most this sequence takes: its token, counts, literals and offset)
		if ( (size_t) ( end - op ) < 1 + literals / 255 + 1 + literals + 2 + extra / 255 + 1 ) return 0;
		*op++ = (uint8_t) ( ( literals < 15 ? literals : 15 ) << 4 | ( extra < 15 ? extra : 15 ) );
		if ( literals >= 15 ) op = putCount( op, literals );
		for ( size_t k = 0; k < literals; ++k ) *op++ = in[anchor + k];
		const size_t offset = i - candidate;
		*op++ = (uint8_t) offset;
		*op++ = (uint8_t) ( offset >> 8 );
		if ( extra >= 15 ) op = putCount( op, extra );
		i += length;
		anchor = i;
	}
	// (the last literals)
	const size_t literals = size - anchor;
	if ( (size_t) ( end - op ) < 1 + literals / 255 + 1 + literals ) return 0;
	*op++ = (uint8_t) ( ( literals < 15 ? literals : 15 ) << 4 );
	if ( literals >= 15 ) op = putCount( op, literals );
	for ( size_t k = 0; k < literals; ++k ) *op++ = in[anchor + k];
	return (size_t) ( op - out );
}
