// packing (pack.h): LZ4's block format from its high-compression encoder, when the build has deps/lz4; LZMA1 from liblzma, when it has
// deps/xz
#include "pack.h"

#include <lucid/messages.h>

#include <algorithm>

#ifdef LUCID_HAVE_LZ4
#include <lz4hc.h>
#endif
#ifdef LUCID_HAVE_LZMA
#include <lzma.h>
#endif

namespace lucid {

uint32_t packMethods() {
	uint32_t m = 0;
#ifdef LUCID_HAVE_LZ4
	m |= 1u << LUCID_PACK_LZ4;
#endif
#ifdef LUCID_HAVE_LZMA
	m |= 1u << LUCID_PACK_LZMA;
#endif
	return m;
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
#endif
#ifdef LUCID_HAVE_LZMA
	// (lc 0, lp 1, pb 1: the SH-4's 16-bit instructions, the engine's program packed smallest of those tried, and lc + lp within what the
	// stub unpacks; liblzma's default level, the highest no smaller; the dictionary the run, as it is unpacked in its place)
	lzma_options_lzma o;
	if ( method == LUCID_PACK_LZMA && size > 0 && size < 0xFFFFFFFFu && !lzma_lzma_preset( &o, LZMA_PRESET_DEFAULT ) ) {
		o.lc = 0;
		o.lp = 1;
		o.pb = 1;
		o.dict_size = std::max<uint32_t>( LZMA_DICT_SIZE_MIN, (uint32_t) size );
		o.ext_flags = 0; // (no end marker: the run's size is known)
		o.ext_size_low = (uint32_t) size;
		o.ext_size_high = 0;
		const lzma_filter filters[] = { { LZMA_FILTER_LZMA1EXT, &o }, { LZMA_VLI_UNKNOWN, nullptr } };
		out.resize( 5 + size + size / 8 + 4096 );
		size_t n = 5;
		if ( lzma_raw_buffer_encode( filters, nullptr, data, size, out.data(), &n, out.size() ) == LZMA_OK && n < size ) {
			out[0] = (uint8_t) ( ( o.pb * 5 + o.lp ) * 9 + o.lc );
			for ( int k = 0; k < 4; ++k ) out[1 + k] = (uint8_t) ( o.dict_size >> ( 8 * k ) );
			out.resize( n );
		} else out.clear();
	}
#endif
	(void) method;
	(void) data;
	(void) size;
	return out;
}

} // namespace lucid
