#include "program.h"
#include "bytes.h"
#include "pack.h"

#include <lucid/core.h>
#include <algorithm>
#include <cstdio>
#include <cstdlib>
#include <cxxabi.h>
#include <lucid/messages.h>

namespace lucid {

// (P0/P1/P2/P3 all reach main RAM through its low 29 bits)
static bool inRam( uint32_t address, uint32_t size ) {
	const uint32_t physical = address & 0x1FFFFFFF;
	return physical >= 0x0C010000 && physical + size <= 0x0D000000 && physical + size >= physical;
}

// a symbol as it reads in C or C++: the SH's leading underscore gone, a C++ name demangled
static std::string readable( std::string name ) {
	if ( !name.empty() && name[0] == '_' ) name.erase( 0, 1 );
	if ( name.rfind( "_Z", 0 ) == 0 ) {
		int status = 0;
		if ( char* plain = abi::__cxa_demangle( name.c_str(), nullptr, nullptr, &status ) ) {
			if ( status == 0 ) name = plain;
			std::free( plain );
		}
	}
	return name;
}

bool readElf( const std::vector<uint8_t>& file, Program& program, std::string& error ) {
	Reader r( file );
	if ( file.size() < 52 || file[0] != 0x7F || file[1] != 'E' || file[2] != 'L' || file[3] != 'F' ) { error = "not an ELF"; return false; }
	if ( file[4] != 1 || file[5] != 1 ) { error = "not a 32-bit little-endian ELF"; return false; }
	r.at = 18;
	const uint16_t machine = r.u16();
	if ( machine != 42 ) { error = "not for the SH (machine " + std::to_string( machine ) + ")"; return false; }
	r.at = 24;
	program = Program{};
	program.entry = r.u32();
	const uint32_t phoff = r.u32();
	r.at = 42;
	const uint16_t phentsize = r.u16(), phnum = r.u16();
	if ( r.bad || phentsize < 32 || (uint64_t) phoff + (uint64_t) phentsize * phnum > file.size() ) { error = "bad program headers"; return false; }
	for ( uint16_t i = 0; i < phnum; ++i ) {
		Reader h( file.data() + phoff + (size_t) i * phentsize, phentsize );
		const uint32_t type = h.u32(), offset = h.u32(), vaddr = h.u32();
		(void) h.u32(); // (paddr)
		const uint32_t filesz = h.u32(), memsz = h.u32();
		if ( type != 1 || memsz == 0 ) continue; // (PT_LOAD only)
		if ( (uint64_t) offset + filesz > file.size() || memsz < filesz ) { error = "a segment past the file's end"; return false; }
		if ( !inRam( vaddr, memsz ) ) {
			char text[96];
			std::snprintf( text, sizeof( text ), "a segment at 0x%08x (+%u) is not in RAM past 0x8c010000", vaddr, memsz );
			error = text;
			return false;
		}
		Program::Record record;
		record.address = vaddr;
		record.bytes.assign( file.begin() + offset, file.begin() + offset + filesz );
		record.zeros = memsz - filesz;
		program.bytes += filesz;
		program.crc = lucid_crc32( program.crc, record.bytes.data(), record.bytes.size() );
		program.records.push_back( std::move( record ) );
	}
	if ( program.records.empty() ) { error = "nothing to load"; return false; }
	// (its functions, from its symbol table: anything amiss there, and there are none)
	r.at = 32;
	const uint32_t shoff = r.u32();
	r.at = 46;
	const uint16_t shentsize = r.u16(), shnum = r.u16();
	if ( !r.bad && shentsize >= 40 && (uint64_t) shoff + (uint64_t) shentsize * shnum <= file.size() ) {
		const auto section = [&]( uint32_t i, uint32_t& type, uint32_t& offset, uint32_t& size, uint32_t& link ) {
			Reader h( file.data() + shoff + (size_t) i * shentsize, shentsize );
			h.u32();
			type = h.u32();
			h.u32(), h.u32();
			offset = h.u32();
			size = h.u32();
			link = h.u32();
			return (uint64_t) offset + size <= file.size();
		};
		for ( uint16_t i = 0; i < shnum; ++i ) {
			uint32_t type, offset, size, link, stype, soffset, ssize, slink;
			if ( !section( i, type, offset, size, link ) || type != 2 || link >= shnum || !section( link, stype, soffset, ssize, slink ) ) continue;
			for ( uint32_t at = offset; at + 16 <= offset + size; at += 16 ) {
				Reader s( file.data() + at, 16 );
				const uint32_t name = s.u32(), value = s.u32(), length = s.u32();
				const uint8_t info = s.u8();
				if ( ( info & 0xF ) != 2 || !value || name >= ssize ) continue; // (STT_FUNC)
				const char* text = (const char*) file.data() + soffset + name;
				const void* end = std::memchr( text, 0, ssize - name );
				program.functions.push_back( { value, length, readable( std::string( text, end ? (const char*) end - text : ssize - name ) ) } );
			}
		}
		std::sort( program.functions.begin(), program.functions.end(), []( const Symbol& a, const Symbol& b ) { return a.address < b.address; } );
	}
	return true;
}

std::string nameOf( const std::vector<Symbol>& functions, uint32_t address ) {
	auto it = std::upper_bound( functions.begin(), functions.end(), address, []( uint32_t a, const Symbol& s ) { return a < s.address; } );
	if ( it == functions.begin() ) return "";
	--it;
	if ( address - it->address >= std::max<uint32_t>( it->size, 1 ) ) return "";
	char offset[16];
	std::snprintf( offset, sizeof( offset ), "+0x%x", address - it->address );
	return it->name + offset;
}

std::vector<std::vector<uint8_t>> uploadMessages( const Program& program, size_t payload, const std::string& name, bool run, uint32_t methods ) {
	std::vector<std::vector<uint8_t>> out;
	Writer begin;
	begin.u8( LUCID_UPLOAD_BEGIN ).u32( program.entry ).u32( (uint32_t) program.bytes ).u32( program.crc ).u32( run ? LUCID_UPLOAD_RUN : 0 );
	begin.text( name.substr( 0, payload - begin.bytes.size() ) );
	out.push_back( std::move( begin.bytes ) );
	const size_t chunk = payload - 5;
	for ( const auto& record : program.records ) {
		std::vector<uint8_t> packed;
		uint8_t method = 0;
		for ( uint8_t m = 1; m < 32; ++m ) {
			if ( !( methods & ( 1u << m ) ) ) continue;
			std::vector<uint8_t> p = pack( m, record.bytes.data(), record.bytes.size() );
			if ( !p.empty() && ( packed.empty() || p.size() < packed.size() ) ) { packed = std::move( p ); method = m; }
		}
		if ( !packed.empty() ) {
			Writer w;
			w.u8( LUCID_UPLOAD_PACKED ).u8( method ).u32( record.address ).u32( (uint32_t) record.bytes.size() ).u32( (uint32_t) packed.size() );
			out.push_back( std::move( w.bytes ) );
			for ( size_t at = 0; at < packed.size(); at += payload - 1 ) {
				const size_t n = std::min( payload - 1, packed.size() - at );
				Writer more;
				more.u8( LUCID_UPLOAD_MORE ).raw( packed.data() + at, n );
				out.push_back( std::move( more.bytes ) );
			}
		}
		for ( size_t at = 0; packed.empty() && at < record.bytes.size(); at += chunk ) {
			const size_t n = std::min( chunk, record.bytes.size() - at );
			Writer w;
			w.u8( LUCID_UPLOAD_DATA ).u32( record.address + (uint32_t) at ).raw( record.bytes.data() + at, n );
			out.push_back( std::move( w.bytes ) );
		}
		if ( record.zeros ) {
			Writer w;
			w.u8( LUCID_UPLOAD_ZERO ).u32( record.address + (uint32_t) record.bytes.size() ).u32( record.zeros );
			out.push_back( std::move( w.bytes ) );
		}
	}
	out.push_back( { LUCID_UPLOAD_END } );
	return out;
}

// zlib's stored blocks (no compression: shots are small and this needs no library)
std::vector<uint8_t> encodePng( const uint8_t* rgb, uint32_t width, uint32_t height ) {
	std::vector<uint8_t> raw;
	raw.reserve( ( (size_t) width * 3 + 1 ) * height );
	for ( uint32_t y = 0; y < height; ++y ) {
		raw.push_back( 0 ); // (no filter)
		raw.insert( raw.end(), rgb + (size_t) y * width * 3, rgb + (size_t) ( y + 1 ) * width * 3 );
	}
	Writer z;
	z.u8( 0x78 ).u8( 0x01 );
	for ( size_t at = 0; at < raw.size() || at == 0; ) {
		const size_t n = std::min<size_t>( 65535, raw.size() - at );
		const bool last = at + n >= raw.size();
		z.u8( last ? 1 : 0 ).u16( (uint16_t) n ).u16( (uint16_t) ~n ).raw( raw.data() + at, n );
		at += n;
		if ( last ) break;
	}
	uint32_t a = 1, b = 0;
	for ( uint8_t c : raw ) { a = ( a + c ) % 65521; b = ( b + a ) % 65521; }
	const uint32_t adler = ( b << 16 ) | a;
	z.u8( (uint8_t) ( adler >> 24 ) ).u8( (uint8_t) ( adler >> 16 ) ).u8( (uint8_t) ( adler >> 8 ) ).u8( (uint8_t) adler );

	std::vector<uint8_t> png = { 0x89, 'P', 'N', 'G', '\r', '\n', 0x1A, '\n' };
	const auto chunk = [&]( const char* type, const std::vector<uint8_t>& data ) {
		const uint32_t n = (uint32_t) data.size();
		for ( int s = 24; s >= 0; s -= 8 ) png.push_back( (uint8_t) ( n >> s ) );
		const size_t start = png.size();
		png.insert( png.end(), type, type + 4 );
		png.insert( png.end(), data.begin(), data.end() );
		const uint32_t crc = lucid_crc32( 0, png.data() + start, png.size() - start );
		for ( int s = 24; s >= 0; s -= 8 ) png.push_back( (uint8_t) ( crc >> s ) );
	};
	std::vector<uint8_t> header;
	for ( uint32_t v : { width, height } ) for ( int s = 24; s >= 0; s -= 8 ) header.push_back( (uint8_t) ( v >> s ) );
	header.insert( header.end(), { 8, 2, 0, 0, 0 } ); // (8 bits, RGB)
	chunk( "IHDR", header );
	chunk( "IDAT", z.bytes );
	chunk( "IEND", {} );
	return png;
}

} // namespace lucid
