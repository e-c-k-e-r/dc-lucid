// packing (pack.h): LZ4's block format, from its high-compression encoder, when the build has deps/lz4
#include "pack.h"

#include <lucid/messages.h>

#ifdef LUCID_HAVE_LZ4
#include <lz4hc.h>
#endif

namespace lucid {

uint32_t packMethods() {
#ifdef LUCID_HAVE_LZ4
	return 1u << LUCID_PACK_LZ4;
#else
	return 0;
#endif
}

uint8_t packMethod( uint32_t theirs ) {
	const uint32_t both = theirs & packMethods();
	for ( int m = 31; m > 0; --m )
		if ( both & ( 1u << m ) ) return (uint8_t) m;
	return 0;
}

std::vector<uint8_t> pack( uint8_t method, const uint8_t* data, size_t size ) {
	std::vector<uint8_t> out;
#ifdef LUCID_HAVE_LZ4
	// (its default level: the highest packs the engine's program 0.1 % smaller, several times slower)
	if ( method == LUCID_PACK_LZ4 && size > 0 && size <= (size_t) LZ4_MAX_INPUT_SIZE ) {
		out.resize( (size_t) LZ4_compressBound( (int) size ) );
		const int n = LZ4_compress_HC( (const char*) data, (char*) out.data(), (int) size, (int) out.size(), LZ4HC_CLEVEL_DEFAULT );
		out.resize( n > 0 && (size_t) n < size ? (size_t) n : 0 );
	}
#else
	(void) method;
	(void) data;
	(void) size;
#endif
	return out;
}

} // namespace lucid
