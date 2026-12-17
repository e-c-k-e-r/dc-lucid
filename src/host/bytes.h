// little-endian fields in and out of a message
#pragma once

#include <cstdint>
#include <cstring>
#include <string>
#include <vector>

namespace lucid {

struct Writer {
	std::vector<uint8_t> bytes;
	Writer& u8( uint8_t v ) { bytes.push_back( v ); return *this; }
	Writer& u16( uint16_t v ) { u8( (uint8_t) v ); return u8( (uint8_t) ( v >> 8 ) ); }
	Writer& u32( uint32_t v ) { u16( (uint16_t) v ); return u16( (uint16_t) ( v >> 16 ) ); }
	Writer& i32( int32_t v ) { return u32( (uint32_t) v ); }
	Writer& raw( const void* data, size_t size ) { bytes.insert( bytes.end(), (const uint8_t*) data, (const uint8_t*) data + size ); return *this; }
	Writer& text( const std::string& s ) { return raw( s.data(), s.size() ); }
};

struct Reader {
	const uint8_t* p;
	size_t size, at = 0;
	bool bad = false;
	Reader( const uint8_t* p, size_t size ) : p( p ), size( size ) {}
	explicit Reader( const std::vector<uint8_t>& v ) : p( v.data() ), size( v.size() ) {}
	bool has( size_t n ) { if ( at + n > size ) bad = true; return !bad; }
	uint8_t u8() { return has( 1 ) ? p[at++] : 0; }
	uint16_t u16() { const uint16_t a = u8(); return (uint16_t) ( a | ( u8() << 8 ) ); }
	uint32_t u32() { const uint32_t a = u16(); return a | ( (uint32_t) u16() << 16 ); }
	int32_t i32() { return (int32_t) u32(); }
	// the rest, or up to a zero (a path)
	std::string rest() { std::string s( (const char*) p + at, size - at ); at = size; return s; }
	std::string cstring() {
		const uint8_t* end = (const uint8_t*) std::memchr( p + at, 0, size - at );
		const size_t n = end ? (size_t) ( end - ( p + at ) ) : size - at;
		std::string s( (const char*) p + at, n );
		at += end ? n + 1 : n;
		return s;
	}
	size_t left() const { return size - at; }
	const uint8_t* here() const { return p + at; }
};

} // namespace lucid
