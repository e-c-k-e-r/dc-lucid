// the PC's daemon against a fake console over a pty pair: the console's dcload syscalls (files under the root, never past it; its output),
// a push to the stub and through a running program (packed, when the stub can unpack), a run, a crash named, console lines, GDB's
// bytes, shots (packed too), a program's port, memory read and written, a profile, a reboot, the control port's answers. And the console's unpacking against the PC's packing
#include "../src/host/bytes.h"
#include "../src/host/daemon.h"
#include "../src/host/pack.h"
#include "../src/host/platform.h"

#include <lucid/core.h>
#include <lucid/messages.h>
#include <lucid/pack.h>
#include <lucid/unpack.h>
#ifdef LUCID_HAVE_LZ4
#include <lz4.h>
#endif

#include <algorithm>
#include <atomic>
#include <cstdio>
#include <cstdlib>
#include <cstring>
#include <fcntl.h>
#include <filesystem>
#include <fstream>
#include <sys/socket.h>
#include <thread>
#include <unistd.h>

using namespace lucid;
namespace fs = std::filesystem;

static std::atomic<int> failures{ 0 };
#define CHECK( x ) do { if ( !( x ) ) { std::printf( "FAIL %s:%d: %s\n", __FILE__, __LINE__, #x ); ++failures; } } while ( 0 )

// the console's end: the core over the pty's master, as a stub or a program
struct FakeConsole {
	int fd;
	lucid_link link;
	uint8_t role = LUCID_ROLE_STUB;
	uint32_t session = 0x5000;
	uint32_t capabilities = 0;
	std::map<uint8_t, std::vector<uint8_t>> partial;
	std::vector<std::vector<uint8_t>> files;    // (replies on the file channel)
	std::vector<std::vector<uint8_t>> uploads;  // (upload messages)
	std::vector<uint8_t> console, gdb;
	std::vector<uint8_t> control;               // (control types received)
	std::vector<std::vector<uint8_t>> controls, memory, sockets; // (control messages received, whole; the memory and socket channels')

	static void onWrite( void* user, const uint8_t* bytes, size_t size ) { (void) !::write( ( (FakeConsole*) user )->fd, bytes, size ); }
	static int onReceive( void* user, uint8_t channel, uint8_t flags, const uint8_t* data, size_t size ) {
		auto* f = (FakeConsole*) user;
		if ( channel == LUCID_CHANNEL_CONSOLE ) { f->console.insert( f->console.end(), data, data + size ); return 0; }
		if ( channel == LUCID_CHANNEL_GDB ) { f->gdb.insert( f->gdb.end(), data, data + size ); return 0; }
		auto& m = f->partial[channel];
		m.insert( m.end(), data, data + size );
		if ( flags & LUCID_END ) {
			if ( channel == LUCID_CHANNEL_FILE ) f->files.push_back( m );
			else if ( channel == LUCID_CHANNEL_UPLOAD ) f->uploads.push_back( m );
			else if ( channel == LUCID_CHANNEL_CONTROL && !m.empty() ) {
				f->control.push_back( m[0] );
				f->controls.push_back( m );
			} else if ( channel == LUCID_CHANNEL_MEMORY ) f->memory.push_back( m );
			else if ( channel == LUCID_CHANNEL_SOCKET ) f->sockets.push_back( m );
			m.clear();
		}
		return 0;
	}
	void start( uint8_t as ) {
		role = as;
		++session;
		partial.clear();
		lucid_callbacks c{ this, onWrite, onReceive, nullptr };
		lucid_hello self{};
		self.role = role;
		self.session = session;
		self.capabilities = capabilities;
		std::snprintf( self.name, sizeof( self.name ), role == LUCID_ROLE_STUB ? "fake stub" : "fake program" );
		lucid_link_init( &link, &c, &self, 50, os::millis() );
	}
	void pump() {
		uint8_t buffer[4096];
		const ssize_t n = ::read( fd, buffer, sizeof( buffer ) );
		const uint32_t now = os::millis();
		if ( n > 0 ) lucid_link_input( &link, buffer, (size_t) n, now );
		lucid_link_poll( &link, now );
	}
	// a whole message, a frame at a time
	void send( uint8_t channel, const std::vector<uint8_t>& bytes ) {
		size_t at = 0;
		do {
			while ( !lucid_link_space( &link ) ) { pump(); usleep( 500 ); }
			const size_t n = std::min( (size_t) lucid_link_payload( &link ), bytes.size() - at );
			lucid_link_send( &link, channel, at + n == bytes.size() ? LUCID_END : 0, bytes.data() + at, n, os::millis() );
			at += n;
		} while ( at < bytes.size() );
	}
	template <typename F> bool until( F done, int ms = 5000 ) {
		const uint32_t end = os::millis() + (uint32_t) ms;
		while ( !done() ) {
			if ( (int32_t) ( os::millis() - end ) > 0 ) return false;
			pump();
			usleep( 200 );
		}
		return true;
	}
	// a dcload syscall, answered
	std::vector<uint8_t> call( const Writer& request ) {
		files.clear();
		send( LUCID_CHANNEL_FILE, request.bytes );
		CHECK( until( [&] { return !files.empty(); } ) );
		return files.empty() ? std::vector<uint8_t>{} : files.front();
	}
};

static int32_t resultOf( const std::vector<uint8_t>& reply ) { Reader r( reply ); r.u32(); return r.i32(); }

// a control port command, and its answer's line
static std::string command( uint16_t port, const std::string& line, const std::vector<uint8_t>* payload = nullptr, std::vector<uint8_t>* data = nullptr ) {
	std::string error;
	const auto s = os::connectTcp( "127.0.0.1", port, error );
	if ( s == os::BAD_SOCKET ) return "no connection";
	timeval t{ 20, 0 };
	setsockopt( (int) s, SOL_SOCKET, SO_RCVTIMEO, &t, sizeof( t ) );
	const std::string out = line + "\n";
	os::sendAll( s, out.data(), out.size() );
	if ( payload ) os::sendAll( s, payload->data(), payload->size() );
	std::string answer;
	char c;
	while ( os::receive( s, &c, 1 ) == 1 && c != '\n' ) answer += c;
	if ( data && answer.rfind( "ok ", 0 ) == 0 ) {
		data->resize( std::strtoul( answer.c_str() + 3, nullptr, 10 ) );
		size_t at = 0;
		while ( at < data->size() ) {
			const long n = os::receive( s, data->data() + at, data->size() - at );
			if ( n <= 0 ) break;
			at += (size_t) n;
		}
	}
	os::closeSocket( s );
	return answer;
}

// an SH ELF: code at 0x8c010000, data with .bss at 0x8c020000, and a symbol table: _main (0x8c010000, 0x100 long), and step(int)
// (0x8c010100, 0x20) as C++ names it
static std::vector<uint8_t> makeElf( std::vector<uint8_t>& code, std::vector<uint8_t>& data ) {
	code.resize( 3000 );
	data.resize( 100 );
	for ( size_t i = 0; i < code.size(); ++i ) code[i] = (uint8_t) ( i * 7 );
	for ( size_t i = 0; i < data.size(); ++i ) data[i] = (uint8_t) ( 200 + i );
	Writer w;
	w.u8( 0x7F ).text( "ELF" ).u8( 1 ).u8( 1 ).u8( 1 ).u8( 0 ).raw( "\0\0\0\0\0\0\0\0", 8 );
	w.u16( 2 ).u16( 42 ).u32( 1 ).u32( 0x8c010000 ).u32( 52 ).u32( 3284 ).u32( 0 ).u16( 52 ).u16( 32 ).u16( 2 ).u16( 40 ).u16( 3 ).u16( 0 );
	const uint32_t at = 52 + 64;
	w.u32( 1 ).u32( at ).u32( 0x8c010000 ).u32( 0x8c010000 ).u32( 3000 ).u32( 3000 ).u32( 5 ).u32( 4 );
	w.u32( 1 ).u32( at + 3000 ).u32( 0x8c020000 ).u32( 0x8c020000 ).u32( 100 ).u32( 400 ).u32( 6 ).u32( 4 );
	w.raw( code.data(), code.size() ).raw( data.data(), data.size() );
	// (3216: the symbols; 3264: their names; 3284: the sections, none, the symbols, the names)
	w.raw( std::vector<uint8_t>( 16, 0 ).data(), 16 );
	w.u32( 1 ).u32( 0x8c010000 ).u32( 0x100 ).u8( 0x12 ).u8( 0 ).u16( 1 );
	w.u32( 7 ).u32( 0x8c010100 ).u32( 0x20 ).u8( 0x12 ).u8( 0 ).u16( 1 );
	w.raw( "\0_main\0__Z4stepi\0", 17 );
	w.raw( "\0\0\0", 3 );
	w.raw( std::vector<uint8_t>( 40, 0 ).data(), 40 );
	w.u32( 0 ).u32( 2 ).u32( 0 ).u32( 0 ).u32( 3216 ).u32( 48 ).u32( 2 ).u32( 1 ).u32( 4 ).u32( 16 );
	w.u32( 0 ).u32( 3 ).u32( 0 ).u32( 0 ).u32( 3264 ).u32( 17 ).u32( 0 ).u32( 0 ).u32( 1 ).u32( 0 );
	return w.bytes;
}

// the stub's side of an upload: what it was given, checked (and how many runs came packed)
static bool takeUpload( FakeConsole& f, const std::vector<uint8_t>& code, const std::vector<uint8_t>& data, int* packed = nullptr ) {
	if ( !f.until( [&] { return !f.uploads.empty() && f.uploads.back()[0] == LUCID_UPLOAD_END; }, 10000 ) ) return false;
	std::map<uint32_t, uint8_t> memory;
	uint32_t entry = 0, crc = 0, expected = 0, zeroAt = 0, zeroSize = 0, runAt = 0;
	lucid_unpack unpack{};
	std::vector<uint8_t> run;
	bool bad = false;
	if ( packed ) *packed = 0;
	for ( auto& m : f.uploads ) {
		Reader r( m );
		switch ( r.u8() ) {
			case LUCID_UPLOAD_BEGIN: entry = r.u32(); r.u32(); expected = r.u32(); break;
			case LUCID_UPLOAD_DATA: {
				const uint32_t address = r.u32();
				crc = lucid_crc32( crc, r.here(), r.left() );
				for ( size_t i = 0; i < r.left(); ++i ) memory[address + (uint32_t) i] = r.here()[i];
			} break;
			case LUCID_UPLOAD_ZERO: zeroAt = r.u32(); zeroSize = r.u32(); break;
			case LUCID_UPLOAD_PACKED: {
				const uint8_t method = r.u8();
				runAt = r.u32();
				run.assign( r.u32(), 0 );
				lucid_unpack_begin( &unpack, method, run.data(), (uint32_t) run.size(), r.u32() );
				if ( packed ) ++*packed;
			} break;
			case LUCID_UPLOAD_MORE: {
				// (as the stub: a bounded amount at a time)
				size_t at = 0;
				do {
					const uint32_t from = unpack.at;
					at += lucid_unpack_input( &unpack, r.here() + at, r.left() - at, 256 );
					crc = lucid_crc32( crc, run.data() + from, unpack.at - from );
					for ( uint32_t i = from; i < unpack.at; ++i ) memory[runAt + i] = run[i];
				} while ( !unpack.bad && ( at < r.left() || lucid_unpack_owed( &unpack ) ) );
				bad = bad || unpack.bad;
			} break;
		}
	}
	bool ok = !bad && entry == 0x8c010000 && crc == expected && zeroAt == 0x8c020000 + 100 && zeroSize == 300;
	for ( size_t i = 0; i < code.size(); ++i ) ok = ok && memory[0x8c010000 + (uint32_t) i] == code[i];
	for ( size_t i = 0; i < data.size(); ++i ) ok = ok && memory[0x8c020000 + (uint32_t) i] == data[i];
	Writer result;
	result.u8( LUCID_CONTROL_RESULT ).i32( ok ? 0 : 1 ).text( ok ? "loaded" : "bad" );
	f.uploads.clear();
	f.send( LUCID_CHANNEL_CONTROL, result.bytes );
	return ok;
}

// the console's unpacking against the PC's packing, each method this build packs with: runs of several kinds, their packed bytes in
// pieces of every size, a bounded amount written at a time; then bytes that are not a packed run (garbage, or a packed one damaged), which
// must never write outside the run nor take more than it was told there are
static void testUnpack() {
	uint32_t seed = 1;
	const auto next = [&] { seed = seed * 1103515245u + 12345u; return seed >> 16; };
	std::vector<std::vector<uint8_t>> runs( 5 );
	runs[0].assign( 70000, 0 ); // (matches longer than 64 KB, of one byte back)
	const char* text = "lucid drives a running Dreamcast from a PC over the coder cable. ";
	for ( size_t i = 0; i < 50000; ++i ) runs[1].push_back( (uint8_t) text[( i + i / 997 ) % std::strlen( text )] );
	for ( size_t i = 0; i < 100000; ++i ) runs[2].push_back( (uint8_t) ( next() % 9 == 0 ? next() : ( i * 13 ) / 7 ) );
	for ( size_t i = 0; i < 60000; ++i ) runs[3].push_back( (uint8_t) ( ( i / 300 ) % 2 ? next() : i % 251 ) );
	for ( size_t i = 0; i < 64; ++i ) runs[4].push_back( (uint8_t) ( i % 3 ) ); // (shorter than a symbol's bytes)
	for ( const uint8_t method : { (uint8_t) LUCID_PACK_LZ4, (uint8_t) LUCID_PACK_LZMA } ) {
		if ( !( packMethods() & ( 1u << method ) ) ) { std::printf( "(no packing with %u in this build: its unpacking untested)\n", method ); continue; }
		std::vector<std::vector<uint8_t>> packs;
		for ( auto& run : runs ) {
			packs.push_back( pack( method, run.data(), run.size() ) );
			CHECK( !packs.back().empty() && packs.back().size() < run.size() );
			for ( int trial = 0; trial < 6 && !packs.back().empty(); ++trial ) {
				std::vector<uint8_t> out( run.size() + 64, 0xA5 );
				lucid_unpack u;
				const auto& p = packs.back();
				lucid_unpack_begin( &u, method, out.data() + 32, (uint32_t) run.size(), (uint32_t) p.size() );
				size_t at = 0;
				int turns = 0;
				while ( !u.bad && ( at < p.size() || lucid_unpack_owed( &u ) ) && ++turns < 10000000 ) {
					const size_t piece = std::min( p.size() - at, (size_t) ( trial == 0 ? 1 : 1 + next() % 2000 ) );
					at += lucid_unpack_input( &u, p.data() + at, piece, trial == 1 ? 1 : 1 + next() % 512 );
				}
				CHECK( lucid_unpack_done( &u ) && at == p.size() );
				CHECK( std::memcmp( out.data() + 32, run.data(), run.size() ) == 0 );
				CHECK( std::all_of( out.begin(), out.begin() + 32, []( uint8_t b ) { return b == 0xA5; } ) );
				CHECK( std::all_of( out.end() - 32, out.end(), []( uint8_t b ) { return b == 0xA5; } ) );
				// (and a byte past the packed ones: bad)
				const uint8_t extra = 0;
				lucid_unpack_input( &u, &extra, 1, 256 );
				CHECK( u.bad );
			}
		}
		for ( int trial = 0; trial < 3000; ++trial ) {
			std::vector<uint8_t> in;
			if ( trial % 2 ) {
				in = packs[trial % packs.size()];
				for ( int k = 0; k < 1 + trial % 5; ++k ) in[next() % in.size()] = (uint8_t) next();
			} else {
				if ( method == LUCID_PACK_LZMA ) in = { 0x5D, 0, 0, 1, 0, 0 }; // (a valid start, garbage after)
				for ( uint32_t k = 0, n = 1 + next() % 400; k < n; ++k ) in.push_back( (uint8_t) next() );
			}
			const uint32_t size = 1 + next() % 5000;
			std::vector<uint8_t> out( size + 64, 0xA5 );
			lucid_unpack u;
			lucid_unpack_begin( &u, method, out.data() + 32, size, (uint32_t) in.size() );
			size_t at = 0;
			int turns = 0;
			while ( !u.bad && ( at < in.size() || lucid_unpack_owed( &u ) ) && ++turns < 1000000 ) at += lucid_unpack_input( &u, in.data() + at, in.size() - at, 1 + next() % 300 );
			CHECK( turns < 1000000 );
			CHECK( u.taken <= in.size() );
			CHECK( std::all_of( out.begin(), out.begin() + 32, []( uint8_t b ) { return b == 0xA5; } ) );
			CHECK( std::all_of( out.end() - 32, out.end(), []( uint8_t b ) { return b == 0xA5; } ) );
		}
	}
	// (an unknown method, and a run never begun: bad, nothing taken)
	lucid_unpack u{};
	const uint8_t b = 0x10;
	CHECK( lucid_unpack_input( &u, &b, 1, 256 ) == 1 && u.bad );
	uint8_t one = 0;
	lucid_unpack_begin( &u, 99, &one, 1, 1 );
	CHECK( u.bad && lucid_unpack_input( &u, &b, 1, 256 ) == 0 );
}

// the console's packing (for shots), unpacked by the core and by lz4 itself: framebuffer-like runs (flat, gradients, noise), text, zeros,
// random, 1 byte to 64 KB; and too little room: 0
static void testPack() {
	uint32_t seed = 7;
	const auto next = [&] { seed = seed * 1103515245u + 12345u; return seed >> 16; };
	std::vector<std::vector<uint8_t>> runs;
	for ( size_t size : { (size_t) 1, (size_t) 12, (size_t) 13, (size_t) 100, (size_t) 16384, (size_t) 65536 } ) {
		std::vector<uint8_t> flat( size ), gradient( size ), noisy( size ), text( size ), random( size );
		for ( size_t i = 0; i < size; ++i ) {
			const uint16_t pixel = (uint16_t) ( ( i / 2 ) % 640 < 320 ? 0xF800 : 0x001F ), ramp = (uint16_t) ( ( i / 2 ) % 640 * 31 / 640 );
			flat[i] = (uint8_t) ( i & 1 ? pixel >> 8 : pixel );
			gradient[i] = (uint8_t) ( i & 1 ? ramp >> 8 : ramp );
			noisy[i] = (uint8_t) ( flat[i] ^ ( next() % 7 == 0 ? next() & 3 : 0 ) );
			text[i] = (uint8_t) "the console's screen, packed: "[i % 30];
			random[i] = (uint8_t) next();
		}
		for ( auto* r : { &flat, &gradient, &noisy, &text, &random } ) runs.push_back( *r );
		runs.push_back( std::vector<uint8_t>( size, 0 ) );
	}
	std::vector<uint16_t> table( LUCID_PACK_TABLE );
	for ( const auto& run : runs ) {
		std::vector<uint8_t> packed( run.size() + run.size() / 255 + 16 );
		const size_t n = lucid_pack_lz4( run.data(), run.size(), packed.data(), packed.size(), table.data() );
		CHECK( n > 0 && n <= packed.size() );
		std::vector<uint8_t> out( run.size() + 1 );
		lucid_unpack u;
		lucid_unpack_begin( &u, LUCID_PACK_LZ4, out.data(), (uint32_t) run.size(), (uint32_t) n );
		size_t at = 0;
		while ( !u.bad && ( at < n || lucid_unpack_owed( &u ) ) ) at += lucid_unpack_input( &u, packed.data() + at, n - at, 4096 );
		CHECK( lucid_unpack_done( &u ) && std::equal( run.begin(), run.end(), out.begin() ) );
#ifdef LUCID_HAVE_LZ4
		std::fill( out.begin(), out.end(), 0 );
		CHECK( LZ4_decompress_safe( (const char*) packed.data(), (char*) out.data(), (int) n, (int) run.size() ) == (int) run.size() );
		CHECK( std::equal( run.begin(), run.end(), out.begin() ) );
#endif
		if ( n > 1 ) CHECK( lucid_pack_lz4( run.data(), run.size(), packed.data(), n - 1, table.data() ) == 0 );
	}
	std::vector<uint8_t> big( 65537 ), room( 70000 );
	CHECK( lucid_pack_lz4( big.data(), big.size(), room.data(), room.size(), table.data() ) == 0 );
}

int main() {
	os::startup();
	testUnpack();
	testPack();
	const fs::path root = fs::temp_directory_path() / ( "lucid_test_" + std::to_string( getpid() ) );
	fs::create_directories( root / "sub" );
	std::ofstream( root / "hello.txt" ) << "hi there";
	const fs::path logPath = root.string() + ".log";

	// the pty: the daemon has its slave as a serial port, the fake console its master
	const int master = posix_openpt( O_RDWR | O_NOCTTY );
	grantpt( master );
	unlockpt( master );
	fcntl( master, F_SETFL, O_NONBLOCK );
	Options o;
	o.transport = ptsname( master );
	o.root = root.string();
	o.controlPort = o.consolePort = o.gdbPort = 0;
	o.echo = false;
	o.logFile = logPath.string();
	o.rto = 50;
	Daemon daemon( o );
	std::string error;
	if ( !daemon.start( error ) ) { std::printf( "FAIL start: %s\n", error.c_str() ); return 1; }
	std::thread running( [&] { daemon.run(); } );

	FakeConsole f;
	f.fd = master;
	f.start( LUCID_ROLE_STUB );
	CHECK( f.until( [&] { return lucid_link_ready( &f.link ); } ) );
	CHECK( f.link.peer.role == LUCID_ROLE_HOST );

	// the log, and the program's output through dcload
	f.send( LUCID_CHANNEL_LOG, std::vector<uint8_t>( { 'l', 'o', 'g', '\n' } ) );
	{
		Writer w;
		w.u32( 1 ).u8( LUCID_DCLOAD_WRITE ).i32( 1 ).text( "stdout\n" );
		CHECK( resultOf( f.call( w ) ) == 7 );
	}
	// (a log client that comes after: what was said before it, then what comes)
	{
		std::string error;
		const auto s = os::connectTcp( "127.0.0.1", daemon.boundControl, error );
		timeval t{ 5, 0 };
		setsockopt( (int) s, SOL_SOCKET, SO_RCVTIMEO, &t, sizeof( t ) );
		os::sendAll( s, "log\n", 4 );
		std::string got;
		char c;
		while ( got.size() < 14 && os::receive( s, &c, 1 ) == 1 ) got += c;
		f.send( LUCID_CHANNEL_LOG, std::vector<uint8_t>( { 'm', 'o', 'r', 'e', '\n' } ) );
		while ( got.size() < 19 && os::receive( s, &c, 1 ) == 1 ) got += c;
		CHECK( got == "ok\nlog\nstdout\nmore\n" );
		os::closeSocket( s );
	}
	// files: read one, list a directory, write one, stat, and not past the root
	int32_t handle;
	{
		Writer w;
		w.u32( 2 ).u8( LUCID_DCLOAD_OPEN ).i32( LUCID_O_RDONLY ).i32( 0 ).text( "/hello.txt" ).u8( 0 );
		handle = resultOf( f.call( w ) );
		CHECK( handle >= 3 );
		Writer r;
		r.u32( 3 ).u8( LUCID_DCLOAD_READ ).i32( handle ).u32( 100 );
		const auto reply = f.call( r );
		CHECK( resultOf( reply ) == 8 && reply.size() == 16 && std::memcmp( reply.data() + 8, "hi there", 8 ) == 0 );
		Writer s;
		s.u32( 4 ).u8( LUCID_DCLOAD_FSTAT ).i32( handle );
		const auto stat = f.call( s );
		Reader sr( stat );
		sr.u32();
		CHECK( sr.i32() == 0 );
		for ( int i = 0; i < 7; ++i ) sr.i32();
		CHECK( sr.i32() == 8 ); // (st_size)
		Writer c;
		c.u32( 5 ).u8( LUCID_DCLOAD_CLOSE ).i32( handle );
		CHECK( resultOf( f.call( c ) ) == 0 );
	}
	{
		Writer w;
		w.u32( 6 ).u8( LUCID_DCLOAD_OPENDIR ).text( "/" ).u8( 0 );
		const int32_t dir = resultOf( f.call( w ) );
		CHECK( dir > 0 );
		std::vector<std::string> names;
		for ( int i = 0; i < 10; ++i ) {
			Writer r;
			r.u32( 7 ).u8( LUCID_DCLOAD_READDIR ).i32( dir );
			const auto reply = f.call( r );
			if ( resultOf( reply ) != 1 ) break;
			names.emplace_back( reply.begin() + 8, reply.end() );
		}
		CHECK( std::find( names.begin(), names.end(), "hello.txt" ) != names.end() );
		CHECK( std::find( names.begin(), names.end(), "sub" ) != names.end() );
	}
	{
		Writer w;
		w.u32( 8 ).u8( LUCID_DCLOAD_OPEN ).i32( LUCID_O_WRONLY | LUCID_O_CREAT | LUCID_O_TRUNC ).i32( 0644 ).text( "/sub/out.txt" ).u8( 0 );
		handle = resultOf( f.call( w ) );
		Writer d;
		d.u32( 9 ).u8( LUCID_DCLOAD_WRITE ).i32( handle ).text( "written" );
		CHECK( resultOf( f.call( d ) ) == 7 );
		Writer c;
		c.u32( 10 ).u8( LUCID_DCLOAD_CLOSE ).i32( handle );
		f.call( c );
		std::ifstream in( root / "sub" / "out.txt" );
		std::string text;
		in >> text;
		CHECK( text == "written" );
	}
	for ( const char* outside : { "/../outside.txt", "../../etc/passwd", "/sub/../../x" } ) {
		Writer w;
		w.u32( 11 ).u8( LUCID_DCLOAD_OPEN ).i32( LUCID_O_RDONLY ).i32( 0 ).text( outside ).u8( 0 );
		CHECK( resultOf( f.call( w ) ) == -1 );
	}

	// the control port
	std::string status = command( daemon.boundControl, "status" );
	CHECK( status.find( "connected=1" ) != std::string::npos && status.find( "role=stub" ) != std::string::npos );

	// a push to the stub, answered while the command waits
	std::vector<uint8_t> code, data;
	const auto elf = makeElf( code, data );
	std::atomic<bool> stop{ false };
	std::atomic<bool> loaded{ false };
	std::thread stub( [&] { loaded = takeUpload( f, code, data ); f.until( [&] { return stop.load(); }, 3000 ); } );
	std::string answer = command( daemon.boundControl, "push test.elf " + std::to_string( elf.size() ), &elf );
	stop = true;
	stub.join();
	CHECK( loaded );
	CHECK( answer == "ok loaded" );

	// a crash, as KallistiOS says it: what has the pushed program's functions is named after it
	{
		const std::string crash = "Unhandled exception: PC 8c010104, code 1, evt 0160\n SR 40000000 PR 8c010010\n"
		                          "-------- Stack Trace (innermost first) ---------\n   8c010008\n   8c0200f0\n"
		                          "-------------- End Stack Trace -----------------\n";
		f.send( LUCID_CHANNEL_LOG, std::vector<uint8_t>( crash.begin(), crash.end() ) );
		f.until( [] { return false; }, 300 );
	}

	// a push while a program runs: it is asked to go back to the stub, which takes it
	f.start( LUCID_ROLE_PROGRAM );
	CHECK( f.until( [&] { return lucid_link_ready( &f.link ); } ) );
	f.until( [&] { return command( daemon.boundControl, "status" ).find( "role=program" ) != std::string::npos; } );
	stop = false;
	loaded = false;
	f.control.clear();
	int packedRuns = -1;
	stub = std::thread( [&] {
		if ( !f.until( [&] { return std::find( f.control.begin(), f.control.end(), LUCID_CONTROL_EXIT ) != f.control.end(); } ) ) return;
		f.capabilities = LUCID_UNPACKS; // (this time a stub that unpacks: the code comes packed, the data, too small to, as it is)
		f.start( LUCID_ROLE_STUB );
		loaded = takeUpload( f, code, data, &packedRuns );
		f.capabilities = 0;
		f.until( [&] { return stop.load(); }, 3000 );
	} );
	answer = command( daemon.boundControl, "push again.elf " + std::to_string( elf.size() ), &elf );
	stop = true;
	stub.join();
	CHECK( loaded );
	CHECK( answer == "ok loaded" );
	CHECK( packedRuns == ( packMethods() ? 1 : 0 ) );

	// a shot from a program
	f.start( LUCID_ROLE_PROGRAM );
	f.until( [&] { return lucid_link_ready( &f.link ); } );
	f.until( [&] { return command( daemon.boundControl, "status" ).find( "role=program" ) != std::string::npos; } );
	f.control.clear();
	stop = false;
	stub = std::thread( [&] {
		if ( !f.until( [&] { return std::find( f.control.begin(), f.control.end(), LUCID_CONTROL_SHOT ) != f.control.end(); } ) ) return;
		Writer shot;
		shot.u16( 4 ).u16( 2 ).u16( 8 ).u8( LUCID_SHOT_RGB565 ).u8( 0 );
		for ( int i = 0; i < 8; ++i ) shot.u16( i % 2 ? 0xF800 : 0x07E0 );
		f.send( LUCID_CHANNEL_SHOT, shot.bytes );
		f.until( [&] { return stop.load(); }, 3000 );
	} );
	std::vector<uint8_t> png;
	answer = command( daemon.boundControl, "shot", nullptr, &png );
	stop = true;
	stub.join();
	CHECK( answer.rfind( "ok ", 0 ) == 0 && answer.find( "4x2" ) != std::string::npos );
	CHECK( png.size() > 8 && png[1] == 'P' && png[2] == 'N' && png[3] == 'G' );
	// (and packed, as a program does when the PC asks for it so: the same 64 x 64 rows as they are, then packed, a block of them packed and
	// a block as they are: the same picture)
	{
		std::vector<uint8_t> rows( 64 * 128 ), pngs[2];
		for ( size_t i = 0; i < rows.size(); i += 2 ) {
			rows[i] = (uint8_t) ( i / 128 );
			rows[i + 1] = 0xF8;
		}
		for ( int packing = 0; packing < 2; ++packing ) {
			f.control.clear();
			stop = false;
			stub = std::thread( [&] {
				if ( !f.until( [&] { return std::find( f.control.begin(), f.control.end(), LUCID_CONTROL_SHOT ) != f.control.end(); } ) ) return;
				Writer shot;
				shot.u16( 64 ).u16( 64 ).u16( 128 ).u8( LUCID_SHOT_RGB565 ).u8( packing ? LUCID_PACK_LZ4 : 0 );
				if ( !packing ) shot.raw( rows.data(), rows.size() );
				else {
					std::vector<uint8_t> packed( 8192 );
					std::vector<uint16_t> table( LUCID_PACK_TABLE );
					const size_t n = lucid_pack_lz4( rows.data(), 4096, packed.data(), packed.size(), table.data() );
					shot.u32( 4096 ).u32( (uint32_t) n ).raw( packed.data(), n );
					shot.u32( 4096 ).u32( 0 ).raw( rows.data() + 4096, 4096 );
				}
				f.send( LUCID_CHANNEL_SHOT, shot.bytes );
				f.until( [&] { return stop.load(); }, 3000 );
			} );
			answer = command( daemon.boundControl, "shot", nullptr, &pngs[packing] );
			stop = true;
			stub.join();
			CHECK( answer.rfind( "ok ", 0 ) == 0 && answer.find( "64x64" ) != std::string::npos );
		}
		CHECK( !pngs[0].empty() && pngs[0] == pngs[1] );
	}

	// console lines and GDB's bytes, both ways
	{
		const auto console = os::connectTcp( "127.0.0.1", daemon.boundConsole, error );
		const auto gdb = os::connectTcp( "127.0.0.1", daemon.boundGdb, error );
		timeval t{ 5, 0 };
		setsockopt( (int) console, SOL_SOCKET, SO_RCVTIMEO, &t, sizeof( t ) );
		setsockopt( (int) gdb, SOL_SOCKET, SO_RCVTIMEO, &t, sizeof( t ) );
		os::sendAll( console, "status\n", 7 );
		os::sendAll( gdb, "$g#67", 5 );
		CHECK( f.until( [&] { return f.console.size() == 7 && f.gdb.size() == 5; } ) );
		CHECK( std::string( f.console.begin(), f.console.end() ) == "status\n" );
		CHECK( std::string( f.gdb.begin(), f.gdb.end() ) == "$g#67" );
		const std::string line = "#1 {\"ok\":true}\n";
		f.send( LUCID_CHANNEL_CONSOLE, std::vector<uint8_t>( line.begin(), line.end() ) );
		f.send( LUCID_CHANNEL_GDB, std::vector<uint8_t>( { '+', '$', 'O', 'K', '#', '9', 'a' } ) );
		std::string got, gotGdb;
		char buffer[256];
		std::thread pumping( [&] { f.until( [&] { return stop.load(); }, 3000 ); } );
		stop = false;
		while ( got.size() < line.size() ) { const long n = os::receive( console, buffer, sizeof( buffer ) ); if ( n <= 0 ) break; got.append( buffer, (size_t) n ); }
		while ( gotGdb.size() < 7 ) { const long n = os::receive( gdb, buffer, sizeof( buffer ) ); if ( n <= 0 ) break; gotGdb.append( buffer, (size_t) n ); }
		stop = true;
		pumping.join();
		CHECK( got == line );
		CHECK( gotGdb == "+$OK#9a" );
		os::closeSocket( console );
		os::closeSocket( gdb );
	}

	// a run: the push's answer, then the program's log (framed), then how it ended, said by the stub it went back to
	{
		f.start( LUCID_ROLE_STUB );
		CHECK( f.until( [&] { return lucid_link_ready( &f.link ); } ) );
		f.until( [&] { return command( daemon.boundControl, "status" ).find( "role=stub" ) != std::string::npos; } );
		std::string error;
		const auto s = os::connectTcp( "127.0.0.1", daemon.boundControl, error );
		timeval t{ 10, 0 };
		setsockopt( (int) s, SOL_SOCKET, SO_RCVTIMEO, &t, sizeof( t ) );
		const std::string head = "run test.elf " + std::to_string( elf.size() ) + "\n";
		os::sendAll( s, head.data(), head.size() );
		os::sendAll( s, elf.data(), elf.size() );
		stop = false;
		loaded = false;
		stub = std::thread( [&] {
			loaded = takeUpload( f, code, data );
			f.send( LUCID_CHANNEL_LOG, std::vector<uint8_t>( { 'h', 'e', 'l', 'l', 'o', '\n' } ) );
			f.start( LUCID_ROLE_STUB );
			f.until( [&] { return lucid_link_ready( &f.link ); } );
			Writer exited;
			exited.u8( LUCID_CONTROL_EXITED ).i32( 9 );
			f.send( LUCID_CHANNEL_CONTROL, exited.bytes );
			f.until( [&] { return stop.load(); }, 3000 );
		} );
		std::string got;
		char c;
		while ( os::receive( s, &c, 1 ) == 1 ) got += c; // (until the daemon lets it go)
		stop = true;
		stub.join();
		os::closeSocket( s );
		CHECK( loaded );
		CHECK( got == "ok loaded\nL6\nhello\nX 9\n" );
	}

	// a program's port: the daemon listens on it, its client a connection given to the program as far as its credit goes, both ways; a close
	// either way; the port gone when the program starts again
	{
		const uint16_t port = (uint16_t) ( 40000 + getpid() % 20000 );
		f.start( LUCID_ROLE_PROGRAM );
		CHECK( f.until( [&] { return lucid_link_ready( &f.link ); } ) );
		f.until( [&] { return command( daemon.boundControl, "status" ).find( "role=program" ) != std::string::npos; } );
		Writer listen;
		listen.u8( LUCID_SOCKET_LISTEN ).u16( 0 ).u16( port );
		f.send( LUCID_CHANNEL_SOCKET, listen.bytes );
		CHECK( f.until( [&] { return command( daemon.boundControl, "status" ).find( "ports=" + std::to_string( port ) ) != std::string::npos; } ) );
		const auto socketMessages = [&]( uint8_t kind ) {
			std::vector<std::vector<uint8_t>> found;
			for ( auto& m : f.sockets ) if ( m[0] == kind ) found.push_back( m );
			return found;
		};
		const auto received = [&]( uint16_t connection ) {
			std::vector<uint8_t> bytes;
			for ( auto& m : socketMessages( LUCID_SOCKET_DATA ) ) if ( ( m[1] | m[2] << 8 ) == connection ) bytes.insert( bytes.end(), m.begin() + 3, m.end() );
			return bytes;
		};
		f.sockets.clear();
		auto s = os::connectTcp( "127.0.0.1", port, error );
		CHECK( s != os::BAD_SOCKET );
		timeval t{ 5, 0 };
		setsockopt( (int) s, SOL_SOCKET, SO_RCVTIMEO, &t, sizeof( t ) );
		CHECK( f.until( [&] { return !socketMessages( LUCID_SOCKET_OPEN ).empty(); } ) );
		const auto open = socketMessages( LUCID_SOCKET_OPEN ).front();
		const uint16_t connection = (uint16_t) ( open[1] | open[2] << 8 );
		CHECK( open.size() == 5 && ( open[3] | open[4] << 8 ) == port );
		Writer credit;
		credit.u8( LUCID_SOCKET_CREDIT ).u16( connection ).u32( 64 );
		f.send( LUCID_CHANNEL_SOCKET, credit.bytes );
		std::vector<uint8_t> sent( 100 );
		for ( size_t i = 0; i < sent.size(); ++i ) sent[i] = (uint8_t) ( i * 3 );
		os::sendAll( s, sent.data(), sent.size() );
		CHECK( f.until( [&] { return received( connection ).size() >= 64; } ) );
		f.until( [] { return false; }, 200 );
		CHECK( received( connection ).size() == 64 ); // (no more than the credit)
		f.send( LUCID_CHANNEL_SOCKET, credit.bytes );
		CHECK( f.until( [&] { return received( connection ).size() == 100; } ) );
		CHECK( received( connection ) == sent );
		Writer back;
		back.u8( LUCID_SOCKET_DATA ).u16( connection ).text( "hello" );
		f.send( LUCID_CHANNEL_SOCKET, back.bytes );
		Writer close;
		close.u8( LUCID_SOCKET_CLOSE ).u16( connection );
		f.send( LUCID_CHANNEL_SOCKET, close.bytes );
		std::string got;
		std::atomic<bool> done{ false };
		std::thread reading( [&] {
			char c;
			while ( os::receive( s, &c, 1 ) == 1 ) got += c; // (until the daemon closes it)
			done = true;
		} );
		f.until( [&] { return done.load(); }, 5000 );
		reading.join();
		os::closeSocket( s );
		CHECK( got == "hello" );
		// (a client that goes: the program is told)
		f.sockets.clear();
		s = os::connectTcp( "127.0.0.1", port, error );
		CHECK( f.until( [&] { return !socketMessages( LUCID_SOCKET_OPEN ).empty(); } ) );
		os::closeSocket( s );
		CHECK( f.until( [&] { return !socketMessages( LUCID_SOCKET_CLOSE ).empty(); } ) );
		// (the program again: its port is gone until it listens again)
		f.start( LUCID_ROLE_PROGRAM );
		CHECK( f.until( [&] { return lucid_link_ready( &f.link ); } ) );
		CHECK( f.until( [&] { return command( daemon.boundControl, "status" ).find( "ports=" ) == std::string::npos; } ) );
		CHECK( os::connectTcp( "127.0.0.1", port, error ) == os::BAD_SOCKET );
	}

	// memory read and written: the console answers on the memory channel (its address, its status, a read's bytes); refused, an error
	{
		f.start( LUCID_ROLE_STUB );
		CHECK( f.until( [&] { return lucid_link_ready( &f.link ); } ) );
		f.until( [&] { return command( daemon.boundControl, "status" ).find( "role=stub" ) != std::string::npos; } );
		for ( int k = 0; k < 3; ++k ) {
			f.controls.clear();
			f.memory.clear();
			stop = false;
			stub = std::thread( [&] {
				if ( k == 0 ) {
					if ( !f.until( [&] { return !f.controls.empty() && f.controls.back()[0] == LUCID_CONTROL_PEEK; } ) ) return;
					Reader r( f.controls.back() );
					r.u8();
					const uint32_t address = r.u32(), size = r.u32();
					Writer w;
					w.u32( address ).i32( 0 );
					for ( uint32_t i = 0; i < size; ++i ) w.u8( (uint8_t) ( address + i ) );
					f.send( LUCID_CHANNEL_MEMORY, w.bytes );
				} else {
					if ( !f.until( [&] { return !f.memory.empty(); } ) ) return;
					Writer w;
					w.u32( 0x8c010000 ).i32( k == 1 ? 0 : -1 );
					f.send( LUCID_CHANNEL_MEMORY, w.bytes );
				}
				f.until( [&] { return stop.load(); }, 3000 );
			} );
			std::vector<uint8_t> got;
			const std::vector<uint8_t> written = { 1, 2, 3, 4 };
			answer = k == 0 ? command( daemon.boundControl, "read 0x8c010000 8", nullptr, &got ) : command( daemon.boundControl, "write 0x8c010000 4", &written );
			stop = true;
			stub.join();
			if ( k == 0 ) CHECK( answer == "ok 8" && got == std::vector<uint8_t>( { 0x00, 0x01, 0x02, 0x03, 0x04, 0x05, 0x06, 0x07 } ) );
			if ( k == 1 ) CHECK( answer == "ok" && f.memory.size() == 1 && f.memory[0] == std::vector<uint8_t>( { 0x00, 0x00, 0x01, 0x8c, 1, 2, 3, 4 } ) );
			if ( k == 2 ) CHECK( answer.rfind( "error refused", 0 ) == 0 );
		}
	}

	// a profile of a program: its samples, counted by the pushed program's functions (main; step(int) at 0x8c010100)
	{
		f.start( LUCID_ROLE_PROGRAM );
		CHECK( f.until( [&] { return lucid_link_ready( &f.link ); } ) );
		f.until( [&] { return command( daemon.boundControl, "status" ).find( "role=program" ) != std::string::npos; } );
		f.control.clear();
		std::vector<uint8_t> report;
		std::atomic<bool> answered{ false };
		std::string profiled;
		std::thread asking( [&] {
			profiled = command( daemon.boundControl, "profile 1 100", nullptr, &report );
			answered = true;
		} );
		const auto profiles = [&] { return std::count( f.control.begin(), f.control.end(), LUCID_CONTROL_PROFILE ); };
		CHECK( f.until( [&] { return profiles() >= 1; } ) );
		Writer samples;
		samples.u32( 0x8c010004 ).u32( 0x8c010008 ).u32( 0x8c010104 ).u32( 0x8c004000 );
		f.send( LUCID_CHANNEL_PROFILE, samples.bytes );
		CHECK( f.until( [&] { return profiles() >= 2; }, 3000 ) ); // (its stop, a second on)
		Writer done;
		done.u8( LUCID_CONTROL_PROFILED ).u32( 4 ).u32( 0 );
		f.send( LUCID_CHANNEL_CONTROL, done.bytes );
		f.until( [&] { return answered.load(); }, 3000 );
		asking.join();
		const std::string text( report.begin(), report.end() );
		CHECK( profiled.rfind( "ok ", 0 ) == 0 );
		CHECK( text.rfind( "4 samples at 100 a second (0 lost)\n", 0 ) == 0 );
		CHECK( text.find( "  50.0 %        2  main\n" ) != std::string::npos );
		CHECK( text.find( "  25.0 %        1  step(int)\n" ) != std::string::npos );
		CHECK( text.find( "  25.0 %        1  (the BIOS or the stub)\n" ) != std::string::npos );
	}

	// a reboot: once it has gone out, the session is over (a rebooting console says nothing), until the console says HELLO again
	f.start( LUCID_ROLE_STUB );
	CHECK( f.until( [&] { return lucid_link_ready( &f.link ); } ) );
	f.until( [&] { return command( daemon.boundControl, "status" ).find( "role=stub" ) != std::string::npos; } );
	f.control.clear();
	CHECK( command( daemon.boundControl, "reboot" ) == "ok" );
	CHECK( f.until( [&] { return std::find( f.control.begin(), f.control.end(), LUCID_CONTROL_REBOOT ) != f.control.end(); } ) );
	usleep( 800000 );
	CHECK( command( daemon.boundControl, "status" ).find( "connected=0" ) != std::string::npos );
	f.start( LUCID_ROLE_STUB );
	CHECK( f.until( [&] { return lucid_link_ready( &f.link ); } ) );
	CHECK( f.until( [&] { return command( daemon.boundControl, "status" ).find( "connected=1" ) != std::string::npos; } ) );

	daemon.stop();
	running.join();
	std::ifstream logged( logPath );
	const std::string text( ( std::istreambuf_iterator<char>( logged ) ), std::istreambuf_iterator<char>() );
	CHECK( text == "log\nstdout\nmore\n"
	               "Unhandled exception: PC 8c010104, code 1, evt 0160\nlucid: PC 8c010104 step(int)+0x4\n"
	               " SR 40000000 PR 8c010010\nlucid: PR 8c010010 main+0x10\n"
	               "-------- Stack Trace (innermost first) ---------\n   8c010008\n   8c0200f0\n"
	               "-------------- End Stack Trace -----------------\n"
	               "lucid: the stack trace, named:\nlucid:    8c010008 main+0x8\nlucid:    8c0200f0 ?\n"
	               "hello\n" );
	fs::remove_all( root );
	fs::remove( logPath );
	std::printf( failures ? "%d FAILED\n" : "all passed\n", failures.load() );
	return failures ? 1 : 0;
}
