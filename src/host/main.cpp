// lucid: `serve` is the daemon (it holds the transport); the other commands ask a daemon, here or on another PC, through its control port
#include "daemon.h"
#include "platform.h"

#include <chrono>
#include <csignal>
#include <cstdio>
#include <cstdlib>
#include <cstring>
#include <fstream>
#include <iostream>
#include <iterator>
#include <thread>

using namespace lucid;

static const char* USAGE =
	"lucid serve <serial device | pty | tcp:host:port | udp[:console]> [--baud N] [--root DIR] [--listen HOST] [--ports CONTROL,CONSOLE,GDB] [--log FILE] [--quiet]\n"
	"lucid [--at HOST:PORT] push PROGRAM.elf     upload a program and run it (a running one is asked to go back to the stub first)\n"
	"lucid [--at HOST:PORT] run PROGRAM.elf [--timeout S]\n"
	"                                            push it, its log until it ends, and its exit code as lucid's (124: timed out; 125: lucid\n"
	"                                            could not say how it ended)\n"
	"lucid [--at HOST:PORT] status | ping | reboot | exit\n"
	"lucid [--at HOST:PORT] shot OUT.png         the program's screen\n"
	"lucid [--at HOST:PORT] profile S [RATE]     where a lucid program spends its time: sampled RATE times a second (1000) for S seconds,\n"
	"                                            by function (of the program this daemon pushed)\n"
	"lucid [--at HOST:PORT] read ADDRESS SIZE    memory, to stdout (main RAM; video memory's 32-bit area, 0xa5000000)\n"
	"lucid [--at HOST:PORT] write ADDRESS        memory, from stdin (main RAM past the stub's 0x8c010000; video memory)\n"
	"lucid [--at HOST:PORT] log                  its log: the last 16 KB of it, then as it comes\n"
	"lucid [--at HOST:PORT] console              its console's lines, both ways (the daemon's control port + 1)\n"
	"  (--at, before or after the command, or LUCID_AT: the daemon's control port, 127.0.0.1:7770 by default; GDB: target remote HOST:7772)\n";

static Daemon* serving = nullptr;
static void interrupted( int ) { if ( serving ) serving->stop(); }

static int serve( int argc, char** argv ) {
	if ( argc < 1 ) { std::fputs( USAGE, stderr ); return 2; }
	Options o;
	o.transport = argv[0];
	for ( int i = 1; i < argc; ++i ) {
		const std::string a = argv[i];
		const auto value = [&]() -> std::string { return i + 1 < argc ? argv[++i] : ""; };
		if ( a == "--baud" ) o.baud = (uint32_t) std::strtoul( value().c_str(), nullptr, 10 );
		else if ( a == "--root" ) o.root = value();
		else if ( a == "--listen" ) o.listen = value();
		else if ( a == "--log" ) o.logFile = value();
		else if ( a == "--quiet" ) o.echo = false;
		else if ( a == "--ports" ) {
			unsigned c = 0, k = 0, g = 0;
			if ( std::sscanf( value().c_str(), "%u,%u,%u", &c, &k, &g ) != 3 ) { std::fputs( "--ports CONTROL,CONSOLE,GDB\n", stderr ); return 2; }
			o.controlPort = (uint16_t) c; o.consolePort = (uint16_t) k; o.gdbPort = (uint16_t) g;
		} else { std::fprintf( stderr, "unknown: %s\n%s", a.c_str(), USAGE ); return 2; }
	}
	Daemon daemon( o );
	std::string error;
	if ( !daemon.start( error ) ) { std::fprintf( stderr, "lucid: %s\n", error.c_str() ); return 1; }
	serving = &daemon;
	std::signal( SIGINT, interrupted );
	std::signal( SIGTERM, interrupted );
	daemon.run();
	serving = nullptr;
	return 0;
}

// a line from the daemon (its answer)
static bool readLine( os::socket_t s, std::string& line ) {
	line.clear();
	char c;
	for ( ;; ) {
		if ( os::receive( s, &c, 1 ) != 1 ) return false;
		if ( c == '\n' ) return true;
		line += c;
	}
}

static bool readBytes( os::socket_t s, std::vector<uint8_t>& out, size_t size ) {
	out.resize( size );
	size_t at = 0;
	while ( at < size ) {
		const long n = os::receive( s, out.data() + at, size - at );
		if ( n <= 0 ) return false;
		at += (size_t) n;
	}
	return true;
}

// what a socket brings, to stdout, until it closes
static int copyOut( os::socket_t s ) {
	char buffer[4096];
	for ( ;; ) {
		const long n = os::receive( s, buffer, sizeof( buffer ) );
		if ( n <= 0 ) break;
		std::fwrite( buffer, 1, (size_t) n, stdout );
		std::fflush( stdout );
	}
	return 0;
}

// both ways between a socket and stdin/stdout, until either closes
static int pipeThrough( os::socket_t s ) {
	std::thread in( [s] {
		char buffer[4096];
		while ( std::fgets( buffer, sizeof( buffer ), stdin ) ) if ( !os::sendAll( s, buffer, std::strlen( buffer ) ) ) break;
		os::shutdownSocket( s );
	} );
	in.detach();
	return copyOut( s );
}

// a run: its push's answer, then the program's log (L<bytes>, then them) until how it ended (X <code>, or E <why>)
static int runOut( os::socket_t s, const std::string& answer, int timeout ) {
	if ( answer.rfind( "ok", 0 ) != 0 ) { std::fprintf( stderr, "lucid: %s\n", answer.c_str() ); return 125; }
	if ( timeout > 0 )
		std::thread( [timeout] {
			std::this_thread::sleep_for( std::chrono::seconds( timeout ) );
			std::fputs( "lucid: timed out\n", stderr );
			std::fflush( stdout );
			std::_Exit( 124 );
		} ).detach();
	std::string line;
	std::vector<uint8_t> bytes;
	while ( readLine( s, line ) ) {
		if ( line[0] == 'L' && readBytes( s, bytes, std::strtoul( line.c_str() + 1, nullptr, 10 ) ) ) {
			std::fwrite( bytes.data(), 1, bytes.size(), stdout );
			std::fflush( stdout );
		} else if ( line[0] == 'X' ) return std::atoi( line.c_str() + 2 );
		else if ( line[0] == 'E' ) { std::fprintf( stderr, "lucid: %s\n", line.c_str() + 2 ); return 125; }
		else break;
	}
	std::fputs( "lucid: the daemon went away\n", stderr );
	return 125;
}

static int ask( const std::string& at, int argc, char** argv ) {
	std::string host, error;
	uint16_t port;
	if ( !os::splitAddress( at, host, port ) ) { std::fprintf( stderr, "lucid: not host:port: %s\n", at.c_str() ); return 2; }
	const std::string command = argv[0];
	if ( command == "console" ) ++port;
	const auto s = os::connectTcp( host, port, error );
	if ( s == os::BAD_SOCKET ) { std::fprintf( stderr, "lucid: %s (is `lucid serve` running?)\n", error.c_str() ); return 1; }
	if ( command == "console" ) return pipeThrough( s );

	std::string request = command;
	std::vector<uint8_t> payload;
	if ( command == "push" || command == "run" ) {
		if ( argc < 2 ) { std::fputs( USAGE, stderr ); return 2; }
		std::ifstream f( argv[1], std::ios::binary );
		if ( !f ) { std::fprintf( stderr, "lucid: cannot read %s\n", argv[1] ); return 1; }
		payload.assign( std::istreambuf_iterator<char>( f ), {} );
		std::string name = argv[1];
		const size_t slash = name.find_last_of( "/\\" );
		if ( slash != std::string::npos ) name = name.substr( slash + 1 );
		request = command + " " + name + " " + std::to_string( payload.size() );
	} else if ( command == "shot" && argc < 2 ) {
		std::fputs( USAGE, stderr );
		return 2;
	} else if ( command == "profile" || command == "read" ) {
		if ( argc < ( command == "read" ? 3 : 2 ) ) { std::fputs( USAGE, stderr ); return 2; }
		for ( int i = 1; i < argc && i < 3; ++i ) request += std::string( " " ) + argv[i];
	} else if ( command == "write" ) {
		if ( argc < 2 ) { std::fputs( USAGE, stderr ); return 2; }
		os::binaryStdio();
		char buffer[65536];
		for ( size_t n; ( n = std::fread( buffer, 1, sizeof( buffer ), stdin ) ) > 0; ) payload.insert( payload.end(), buffer, buffer + n );
		request += std::string( " " ) + argv[1] + " " + std::to_string( payload.size() );
	}
	request += "\n";
	if ( !os::sendAll( s, request.data(), request.size() ) || ( !payload.empty() && !os::sendAll( s, payload.data(), payload.size() ) ) ) {
		std::fputs( "lucid: the daemon went away\n", stderr );
		return 1;
	}
	std::string line;
	if ( !readLine( s, line ) ) { std::fputs( "lucid: no answer\n", stderr ); return 1; }
	if ( command == "log" && line == "ok" ) return copyOut( s ); // (stdin not read: closed, it would end the log)
	if ( ( command == "profile" || command == "read" ) && line.rfind( "ok ", 0 ) == 0 ) {
		if ( command == "read" ) os::binaryStdio();
		std::vector<uint8_t> text;
		if ( !readBytes( s, text, std::strtoul( line.c_str() + 3, nullptr, 10 ) ) ) { std::fputs( "lucid: the profile was cut short\n", stderr ); return 1; }
		std::fwrite( text.data(), 1, text.size(), stdout );
		return 0;
	}
	if ( command == "run" ) return runOut( s, line, argc > 3 && std::strcmp( argv[2], "--timeout" ) == 0 ? std::atoi( argv[3] ) : 0 );
	if ( command == "shot" && line.rfind( "ok ", 0 ) == 0 ) {
		std::vector<uint8_t> png;
		if ( !readBytes( s, png, std::strtoul( line.c_str() + 3, nullptr, 10 ) ) ) { std::fputs( "lucid: the shot was cut short\n", stderr ); return 1; }
		std::ofstream( argv[1], std::ios::binary ).write( (const char*) png.data(), (std::streamsize) png.size() );
		std::printf( "%s %s\n", argv[1], line.substr( line.find( ' ', 3 ) + 1 ).c_str() );
		os::closeSocket( s );
		return 0;
	}
	std::printf( "%s\n", line.c_str() );
	os::closeSocket( s );
	return line.rfind( "ok", 0 ) == 0 ? 0 : 1;
}

int main( int argc, char** argv ) {
	os::startup();
#ifndef _WIN32
	std::signal( SIGPIPE, SIG_IGN );
#endif
	std::string at = std::getenv( "LUCID_AT" ) ? std::getenv( "LUCID_AT" ) : "127.0.0.1:7770";
	// (--at before the command or anywhere after it; serve has none)
	std::vector<char*> words;
	for ( int i = 1; i < argc; ++i ) {
		const bool serving = !words.empty() && std::strcmp( words[0], "serve" ) == 0;
		if ( serving || std::strcmp( argv[i], "--at" ) != 0 ) words.push_back( argv[i] );
		else if ( i + 1 < argc ) at = argv[++i];
		else { std::fputs( USAGE, stderr ); return 2; }
	}
	const int n = (int) words.size();
	if ( n == 0 || std::strcmp( words[0], "--help" ) == 0 || std::strcmp( words[0], "-h" ) == 0 ) { std::fputs( USAGE, stderr ); return n == 0 ? 2 : 0; }
	if ( std::strcmp( words[0], "serve" ) == 0 ) return serve( n - 1, words.data() + 1 );
	return ask( at, n, words.data() );
}
