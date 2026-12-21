#include "daemon.h"
#include "bytes.h"
#include "pack.h"

#include <lucid/messages.h>
#include <lucid/unpack.h>

#include <algorithm>
#include <chrono>
#include <cctype>
#include <cstdio>
#include <cstring>
#include <random>

namespace lucid {

static const char* roleName( uint8_t role ) {
	switch ( role ) {
		case LUCID_ROLE_HOST: return "host";
		case LUCID_ROLE_PROGRAM: return "program";
		case LUCID_ROLE_STUB: return "stub";
		default: return "?";
	}
}

Daemon::Daemon( Options o )
	: options( std::move( o ) ),
	  files( options.root, FileServer::Hooks{
		[this]( const uint8_t* data, size_t size ) { log( data, size ); },
		[this]( uint8_t* data, size_t size ) {
			const size_t n = std::min( size, typed.size() );
			std::memcpy( data, typed.data(), n );
			typed.erase( typed.begin(), typed.begin() + (long) n );
			return n;
		} } ) {}

Daemon::~Daemon() {
	stop();
	if ( logFile ) std::fclose( logFile );
}

void Daemon::say( const std::string& text ) { std::fprintf( stderr, "lucid: %s\n", text.c_str() ); }

void Daemon::post( Event event ) {
	{
		std::lock_guard<std::mutex> lock( eventsMutex );
		events.push_back( std::move( event ) );
	}
	eventsWake.notify_one();
}

bool Daemon::start( std::string& error ) {
	os::startup();
	if ( !options.logFile.empty() && !( logFile = std::fopen( options.logFile.c_str(), "ab" ) ) ) { error = "cannot write " + options.logFile; return false; }
	const uint16_t ports[3] = { options.controlPort, options.consolePort, options.gdbPort };
	uint16_t* bound[3] = { &boundControl, &boundConsole, &boundGdb };
	for ( int i = 0; i < 3; ++i ) {
		listeners[i] = os::listenTcp( options.listen, ports[i], error, bound[i] );
		if ( listeners[i] == os::BAD_SOCKET ) return false;
	}
	{
		std::lock_guard<std::mutex> lock( transportMutex );
		transport = openTransport( options.transport, options.baud, error );
		if ( !transport ) return false;
	}
	startLink( os::millis() );
	running = true;
	transportThread = std::thread( [this] { readTransport(); } );
	for ( int i = 0; i < 3; ++i ) {
		acceptors[i] = std::thread( [this, i] {
			for ( ;; ) {
				const auto s = os::acceptTcp( listeners[i] );
				if ( s == os::BAD_SOCKET ) return;
				if ( !running ) { os::closeSocket( s ); return; }
				Event e{ Event::Accept };
				e.endpoint = (Endpoint) i;
				e.socket = s;
				post( std::move( e ) );
			}
		} );
	}
	const bool serial = options.transport.rfind( "udp", 0 ) != 0 && options.transport.rfind( "tcp:", 0 ) != 0;
	say( "on " + transport->describe() + ( serial ? " at " + std::to_string( options.baud ) + " baud" : "" ) + "; control " + options.listen + ":" + std::to_string( boundControl ) +
		", console :" + std::to_string( boundConsole ) + ", gdb :" + std::to_string( boundGdb ) + "; /pc is " + files.root() );
	return true;
}

// bytes from the console, as they come; a transport that went away is opened again (a cable pulled out and in)
void Daemon::readTransport() {
	std::vector<uint8_t> buffer( 4096 );
	while ( running ) {
		Transport* t;
		{
			std::lock_guard<std::mutex> lock( transportMutex );
			t = transport.get();
		}
		if ( !t ) {
			std::this_thread::sleep_for( std::chrono::milliseconds( 500 ) );
			std::string error;
			auto again = openTransport( options.transport, options.baud, error );
			std::lock_guard<std::mutex> lock( transportMutex );
			if ( again && running ) { transport = std::move( again ); say( "the transport is back" ); }
			continue;
		}
		const long n = t->read( buffer.data(), buffer.size() );
		if ( n > 0 ) {
			Event e{ Event::Bytes };
			e.bytes.assign( buffer.begin(), buffer.begin() + n );
			post( std::move( e ) );
		} else if ( n < 0 ) {
			if ( !running ) return;
			std::lock_guard<std::mutex> lock( transportMutex );
			transport.reset();
			post( Event{ Event::TransportGone } );
		}
	}
}

void Daemon::stop() {
	if ( !running.exchange( false ) ) return;
	eventsWake.notify_all();
	{
		std::lock_guard<std::mutex> lock( transportMutex );
		if ( transport ) transport->close();
	}
	if ( transportThread.joinable() ) transportThread.join();
	for ( int i = 0; i < 3; ++i ) {
		os::shutdownSocket( listeners[i] );
		os::closeSocket( listeners[i] );
		if ( acceptors[i].joinable() ) acceptors[i].join();
	}
	stopForwards();
	for ( auto& [ id, c ] : clients ) os::shutdownSocket( c->socket );
	for ( auto& [ id, c ] : clients ) {
		if ( c->reader.joinable() ) c->reader.join();
		os::closeSocket( c->socket );
	}
	clients.clear();
}

void Daemon::run() {
	while ( running ) {
		std::deque<Event> now;
		{
			std::unique_lock<std::mutex> lock( eventsMutex );
			eventsWake.wait_for( lock, std::chrono::milliseconds( 2 ), [this] { return !events.empty() || !running; } );
			now.swap( events );
		}
		const uint32_t t = os::millis();
		for ( auto& e : now ) onEvent( e, t );
		lucid_link_poll( &link, t );
		pump( t );
		checkDeadlines( t );
	}
}

// the link's

void Daemon::onWrite( void* user, const uint8_t* bytes, size_t size ) {
	auto* d = (Daemon*) user;
	std::lock_guard<std::mutex> lock( d->transportMutex );
	if ( d->transport ) d->transport->write( bytes, size );
}

int Daemon::onReceive( void* user, uint8_t channel, uint8_t flags, const uint8_t* data, size_t size ) {
	( (Daemon*) user )->receive( channel, flags, data, size );
	return 0;
}

void Daemon::onSession( void* user, const lucid_hello* peer ) { ( (Daemon*) user )->sessionStarted( *peer ); }

// the link from nothing: no session until the console says HELLO
void Daemon::startLink( uint32_t now ) {
	// (a session id another each start: the console tells a restart from a HELLO sent twice by it)
	session = (uint32_t) std::random_device{}() ^ now;
	lucid_callbacks callbacks{ this, onWrite, onReceive, onSession };
	lucid_hello self{};
	self.role = LUCID_ROLE_HOST;
	self.session = session;
	std::snprintf( self.name, sizeof( self.name ), "lucid" );
	lucid_link_init( &link, &callbacks, &self, options.rto, now );
}

// (the console reboots as soon as it has it, unanswered: once it has gone out, the session is over, rather than sent again until the
// console says HELLO)
void Daemon::reboot( uint32_t now ) {
	queue( LUCID_CHANNEL_CONTROL, { LUCID_CONTROL_REBOOT } );
	rebootSent = now ? now : 1;
	say( "rebooting the console" );
}

void Daemon::sessionStarted( const lucid_hello& peer ) {
	std::string on;
	{
		std::lock_guard<std::mutex> lock( transportMutex );
		if ( transport ) on = " on " + transport->describe();
	}
	say( std::string( "the console's " ) + roleName( peer.role ) + " (" + peer.name + ") is here" + on );
	// (what was in flight is gone, and the files it had open)
	outgoing.clear();
	incoming.clear();
	files.closeAll();
	pendingFile.clear();
	programRunning = false;
	if ( shotClient ) { reply( shotClient, "error the console started again" ); shotClient = 0; }
	if ( runClient && peer.role == LUCID_ROLE_STUB ) runEndBy = os::millis() + 6000; // (its EXITED, unless it was rebooted)
	if ( profileClient ) { reply( profileClient, "error the console started again" ); profileClient = 0; }
	if ( memoryClient ) { reply( memoryClient, "error the console started again" ); memoryClient = 0; }
	stopForwards(); // (a program that listens again has them back)
	if ( push ) {
		if ( push->uploading ) finishPush( false, "the console started again during the upload" );
		else if ( peer.role == LUCID_ROLE_STUB ) startUpload( os::millis() );
	}
}

void Daemon::receive( uint8_t channel, uint8_t flags, const uint8_t* data, size_t size ) {
	// (streams as they come; messages once whole)
	switch ( channel ) {
		case LUCID_CHANNEL_LOG: log( data, size ); return;
		case LUCID_CHANNEL_CONSOLE:
			for ( auto& [ id, c ] : clients ) if ( c->endpoint == Endpoint::Console ) os::sendAll( c->socket, data, size );
			return;
		case LUCID_CHANNEL_GDB:
			for ( auto& [ id, c ] : clients ) if ( c->endpoint == Endpoint::Gdb ) os::sendAll( c->socket, data, size );
			return;
		default: break;
	}
	auto& m = incoming[channel];
	m.insert( m.end(), data, data + size );
	if ( flags & LUCID_END ) {
		std::vector<uint8_t> whole;
		whole.swap( m );
		message( channel, std::move( whole ) );
	}
}

// RGB from a shot's pixels
// a packed shot as it would have come unpacked: its header, then its rows (false: blocks that don't add up)
static bool unpackShot( std::vector<uint8_t>& shot ) {
	if ( shot.size() < 8 || !shot[7] ) return true;
	std::vector<uint8_t> rows( shot.begin(), shot.begin() + 8 );
	rows[7] = 0;
	Reader r( shot );
	r.at = 8;
	while ( r.left() ) {
		const uint32_t bytes = r.u32(), packed = r.u32();
		if ( r.bad || bytes > ( 1u << 20 ) || r.left() < ( packed ? packed : bytes ) ) return false;
		const size_t at = rows.size();
		rows.resize( at + bytes );
		if ( !packed ) std::memcpy( rows.data() + at, r.here(), bytes );
		else {
			lucid_unpack u;
			lucid_unpack_begin( &u, shot[7], rows.data() + at, bytes, packed );
			size_t taken = 0;
			while ( !u.bad && ( taken < packed || lucid_unpack_owed( &u ) ) ) taken += lucid_unpack_input( &u, r.here() + taken, packed - taken, 1u << 20 );
			if ( !lucid_unpack_done( &u ) ) return false;
		}
		r.at += packed ? packed : bytes;
	}
	shot.swap( rows );
	return true;
}

static bool shotToRgb( const std::vector<uint8_t>& shot, std::vector<uint8_t>& rgb, uint32_t& width, uint32_t& height, std::string& error ) {
	Reader r( shot );
	width = r.u16();
	height = r.u16();
	const uint16_t stride = r.u16();
	const uint8_t format = r.u8();
	r.u8();
	const size_t bpp = format == LUCID_SHOT_RGB888 ? 3 : format == LUCID_SHOT_XRGB8888 ? 4 : 2;
	if ( r.bad || width == 0 || height == 0 || stride < width * bpp || r.left() < (size_t) stride * height ) { error = "a shot of the wrong size"; return false; }
	rgb.resize( (size_t) width * height * 3 );
	for ( uint32_t y = 0; y < height; ++y ) {
		const uint8_t* row = r.here() + (size_t) y * stride;
		uint8_t* out = rgb.data() + (size_t) y * width * 3;
		for ( uint32_t x = 0; x < width; ++x, out += 3 ) {
			const uint8_t* p = row + x * bpp;
			const uint32_t v = format == LUCID_SHOT_XRGB8888 ? ( p[0] | p[1] << 8 | p[2] << 16 ) : format == LUCID_SHOT_RGB888 ? ( p[0] | p[1] << 8 | p[2] << 16 ) : (uint32_t) ( p[0] | p[1] << 8 );
			switch ( format ) {
				case LUCID_SHOT_RGB565: out[0] = (uint8_t) ( ( v >> 11 & 31 ) * 255 / 31 ); out[1] = (uint8_t) ( ( v >> 5 & 63 ) * 255 / 63 ); out[2] = (uint8_t) ( ( v & 31 ) * 255 / 31 ); break;
				case LUCID_SHOT_RGB555: out[0] = (uint8_t) ( ( v >> 10 & 31 ) * 255 / 31 ); out[1] = (uint8_t) ( ( v >> 5 & 31 ) * 255 / 31 ); out[2] = (uint8_t) ( ( v & 31 ) * 255 / 31 ); break;
				default: out[0] = (uint8_t) ( v >> 16 ); out[1] = (uint8_t) ( v >> 8 ); out[2] = (uint8_t) v; break;
			}
		}
	}
	return true;
}

void Daemon::message( uint8_t channel, std::vector<uint8_t> bytes ) {
	switch ( channel ) {
		case LUCID_CHANNEL_FILE: {
			std::vector<uint8_t> answer;
			if ( files.handle( bytes, answer ) ) queue( LUCID_CHANNEL_FILE, std::move( answer ) );
			else pendingFile = std::move( bytes ); // (a read of what is typed: when something is)
		} break;
		case LUCID_CHANNEL_SOCKET: {
			Reader r( bytes );
			const uint8_t kind = r.u8();
			const uint16_t connection = r.u16();
			Client* c = socketClient( connection );
			if ( r.bad ) break;
			if ( kind == LUCID_SOCKET_LISTEN ) {
				const uint16_t port = r.u16();
				if ( !r.bad && port && !forwards.count( port ) ) forward( port );
			} else if ( kind == LUCID_SOCKET_CREDIT && c ) {
				c->credit += r.u32();
				flushSocket( *c );
			} else if ( kind == LUCID_SOCKET_DATA && c ) os::sendAll( c->socket, r.here(), r.left() );
			else if ( kind == LUCID_SOCKET_CLOSE && c ) {
				c->connection = 0; // (over there already: not said back)
				os::shutdownSocket( c->socket );
			}
		} break;
		case LUCID_CHANNEL_MEMORY: {
			if ( !memoryClient ) break;
			Reader r( bytes );
			r.u32();
			const int32_t status = r.i32();
			if ( r.bad || status != 0 ) reply( memoryClient, "error refused: not memory to be read or written there (main RAM; written past 0x8c010000; video memory's 32-bit area, 0xa5000000)" );
			else if ( !memoryRead ) reply( memoryClient, "ok" );
			else {
				const std::vector<uint8_t> data( r.here(), r.here() + r.left() );
				reply( memoryClient, "ok " + std::to_string( data.size() ), &data );
			}
			memoryClient = 0;
		} break;
		case LUCID_CHANNEL_PROFILE:
			if ( !profileClient ) break;
			for ( size_t i = 0; i + 4 <= bytes.size(); i += 4 ) profileSamples.push_back( (uint32_t) bytes[i] | bytes[i + 1] << 8 | bytes[i + 2] << 16 | (uint32_t) bytes[i + 3] << 24 );
			break;
		case LUCID_CHANNEL_SHOT: {
			if ( !shotClient ) break;
			std::vector<uint8_t> rgb;
			uint32_t width, height;
			std::string error;
			if ( !unpackShot( bytes ) ) reply( shotClient, "error a packed shot that did not unpack" );
			else if ( !shotToRgb( bytes, rgb, width, height, error ) ) reply( shotClient, "error " + error );
			else {
				const auto png = encodePng( rgb.data(), width, height );
				reply( shotClient, "ok " + std::to_string( png.size() ) + " " + std::to_string( width ) + "x" + std::to_string( height ), &png );
			}
			shotClient = 0;
		} break;
		case LUCID_CHANNEL_CONTROL: {
			Reader r( bytes );
			switch ( r.u8() ) {
				case LUCID_CONTROL_INFO: say( "console: " + r.rest() ); break;
				case LUCID_CONTROL_RESULT: {
					const int32_t code = r.i32();
					const std::string text = r.rest();
					if ( push && push->uploading ) finishPush( code == 0, text );
					else say( "console: " + std::to_string( code ) + " " + text );
				} break;
				case LUCID_CONTROL_EXITED: {
					const int32_t code = r.i32();
					programRunning = false;
					say( "the program exited (" + std::to_string( code ) + ")" );
					endRun( "X " + std::to_string( code ) );
				} break;
				case LUCID_CONTROL_PROFILED: {
					const uint32_t taken = r.u32(), lost = r.u32();
					endProfile( taken, lost );
				} break;
				case LUCID_CONTROL_RUNNING: {
					char text[48];
					std::snprintf( text, sizeof( text ), "a program runs from 0x%08x", r.u32() );
					say( text );
					programRunning = true;
				} break;
				case LUCID_CONTROL_PING: {
					Writer w;
					w.u8( LUCID_CONTROL_PONG ).u32( r.u32() );
					queue( LUCID_CHANNEL_CONTROL, std::move( w.bytes ) );
				} break;
				case LUCID_CONTROL_PONG:
					if ( pingClient ) { reply( pingClient, "ok " + std::to_string( os::millis() - pingSent ) + " ms" ); pingClient = 0; }
					break;
				default: break;
			}
		} break;
		default: break;
	}
}

void Daemon::queue( uint8_t channel, std::vector<uint8_t> bytes ) { outgoing[channel].push_back( Outgoing{ std::move( bytes ), 0 } ); }

void Daemon::pump( uint32_t now ) {
	if ( !lucid_link_ready( &link ) ) return;
	const size_t payload = lucid_link_payload( &link );
	while ( lucid_link_space( &link ) && !outgoing.empty() ) {
		// (the next channel after the last one served that has something)
		auto it = outgoing.upper_bound( turn );
		if ( it == outgoing.end() ) it = outgoing.begin();
		auto& q = it->second;
		auto& m = q.front();
		const size_t n = std::min( payload, m.bytes.size() - m.at );
		const bool last = m.at + n == m.bytes.size();
		if ( lucid_link_send( &link, it->first, last ? LUCID_END : 0, m.bytes.data() + m.at, n, now ) != 0 ) break;
		m.at += n;
		turn = it->first;
		if ( last ) {
			q.pop_front();
			if ( q.empty() ) outgoing.erase( it );
		}
	}
}

// (a line at a time, so what names a crash's addresses comes right after the line with them)
void Daemon::log( const uint8_t* data, size_t size ) {
	size_t from = 0;
	for ( size_t i = 0; i < size; ++i ) {
		if ( data[i] != '\n' ) {
			if ( logLine.size() < 512 ) logLine += (char) data[i];
			continue;
		}
		out( data + from, i + 1 - from );
		from = i + 1;
		if ( !logLine.empty() && logLine.back() == '\r' ) logLine.pop_back();
		nameLine( logLine );
		logLine.clear();
	}
	if ( from < size ) out( data + from, size - from );
}

// KallistiOS's word of a crash (its exception's PC and PR, and stack traces, as assertions and panics give them too), named
void Daemon::nameLine( const std::string& line ) {
	if ( functions.empty() ) return;
	const auto named = [this]( const char* what, const std::string& hex ) {
		const std::string name = nameOf( functions, (uint32_t) std::strtoul( hex.c_str(), nullptr, 16 ) );
		if ( !name.empty() ) note( std::string( "lucid: " ) + what + " " + hex + " " + name + "\n" );
	};
	size_t at;
	if ( line.rfind( "Unhandled exception: PC ", 0 ) == 0 ) named( "PC", line.substr( 24, 8 ) );
	else if ( line.rfind( " SR ", 0 ) == 0 && ( at = line.find( " PR " ) ) != std::string::npos ) named( "PR", line.substr( at + 4, 8 ) );
	else if ( line.find( "-------- Stack Trace" ) != std::string::npos ) {
		inTrace = true;
		trace.clear();
	} else if ( inTrace && line.find( "End Stack Trace" ) != std::string::npos ) {
		inTrace = false;
		std::string text = "lucid: the stack trace, named:\n";
		for ( const uint32_t a : trace ) {
			char hex[16];
			std::snprintf( hex, sizeof( hex ), "%08x", a );
			const std::string name = nameOf( functions, a );
			text += std::string( "lucid:    " ) + hex + " " + ( name.empty() ? "?" : name ) + "\n";
		}
		if ( !trace.empty() ) note( text );
	} else if ( inTrace && ( at = line.find_first_not_of( ' ' ) ) != std::string::npos && std::isxdigit( (unsigned char) line[at] ) )
		trace.push_back( (uint32_t) std::strtoul( line.c_str() + at, nullptr, 16 ) );
}

void Daemon::note( const std::string& text ) { out( (const uint8_t*) text.data(), text.size() ); }

// the log's bytes to all that take it: the daemon's output, its file, log clients, a run's client, and what a late client is given
void Daemon::out( const uint8_t* data, size_t size ) {
	if ( options.echo ) { std::fwrite( data, 1, size, stdout ); std::fflush( stdout ); }
	if ( logFile ) { std::fwrite( data, 1, size, logFile ); std::fflush( logFile ); }
	for ( auto& [ id, c ] : clients ) if ( c->logStream ) os::sendAll( c->socket, data, size );
	if ( runClient && clients.count( runClient ) ) {
		const std::string head = "L" + std::to_string( size ) + "\n";
		os::sendAll( clients[runClient]->socket, head.data(), head.size() );
		os::sendAll( clients[runClient]->socket, data, size );
	}
	// (the last 16 KB or so, from a line's start)
	recent.append( (const char*) data, size );
	if ( recent.size() > 16384 ) {
		const size_t line = recent.find( '\n', recent.size() - 16384 );
		recent.erase( 0, line == std::string::npos ? recent.size() - 16384 : line + 1 );
	}
}

void Daemon::reply( int client, const std::string& text, const std::vector<uint8_t>* data ) {
	auto it = clients.find( client );
	if ( it == clients.end() ) return;
	const std::string line = text + "\n";
	os::sendAll( it->second->socket, line.data(), line.size() );
	if ( data ) os::sendAll( it->second->socket, data->data(), data->size() );
}

void Daemon::dropClient( int id ) {
	auto it = clients.find( id );
	if ( it == clients.end() ) return;
	os::shutdownSocket( it->second->socket );
	if ( it->second->reader.joinable() ) it->second->reader.join();
	os::closeSocket( it->second->socket );
	clients.erase( it );
}

void Daemon::onEvent( Event& e, uint32_t now ) {
	switch ( e.kind ) {
		case Event::Bytes: lucid_link_input( &link, e.bytes.data(), e.bytes.size(), now ); break;
		case Event::TransportGone: say( "the transport went away; trying it again" ); break;
		case Event::Accept: {
			auto c = std::make_unique<Client>();
			c->id = nextClient++;
			c->endpoint = e.endpoint;
			c->socket = e.socket;
			if ( e.endpoint == Endpoint::Socket ) {
				if ( !++nextConnection ) ++nextConnection;
				c->connection = nextConnection;
				c->port = e.port;
				Writer w;
				w.u8( LUCID_SOCKET_OPEN ).u16( c->connection ).u16( c->port );
				queue( LUCID_CHANNEL_SOCKET, std::move( w.bytes ) );
			}
			const int id = c->id;
			const os::socket_t s = c->socket;
			c->reader = std::thread( [this, id, s] {
				std::vector<uint8_t> buffer( 4096 );
				for ( ;; ) {
					const long n = os::receive( s, buffer.data(), buffer.size() );
					if ( n <= 0 ) break;
					Event b{ Event::ClientBytes };
					b.client = id;
					b.bytes.assign( buffer.begin(), buffer.begin() + n );
					post( std::move( b ) );
				}
				Event gone{ Event::ClientGone };
				gone.client = id;
				post( std::move( gone ) );
			} );
			clients[id] = std::move( c );
		} break;
		case Event::ClientGone: {
			// (the debugger gone: an empty message on its channel, after its last bytes)
			if ( auto it = clients.find( e.client ); it != clients.end() && it->second->endpoint == Endpoint::Gdb && lucid_link_ready( &link ) ) queue( LUCID_CHANNEL_GDB, {} );
			if ( push && push->client == e.client ) push->client = 0;
			if ( shotClient == e.client ) shotClient = 0;
			if ( pingClient == e.client ) pingClient = 0;
			if ( runClient == e.client ) runClient = 0;
			if ( memoryClient == e.client ) memoryClient = 0;
			if ( auto it = clients.find( e.client ); it != clients.end() && it->second->connection && lucid_link_ready( &link ) ) {
				Writer w;
				w.u8( LUCID_SOCKET_CLOSE ).u16( it->second->connection );
				queue( LUCID_CHANNEL_SOCKET, std::move( w.bytes ) );
			}
			if ( profileClient == e.client ) {
				profileClient = 0;
				if ( lucid_link_ready( &link ) && link.peer.role == LUCID_ROLE_PROGRAM ) queue( LUCID_CHANNEL_CONTROL, { LUCID_CONTROL_PROFILE, 0, 0, 0, 0 } );
			}
			dropClient( e.client );
		} break;
		case Event::ClientBytes: {
			auto it = clients.find( e.client );
			if ( it == clients.end() ) break;
			Client& c = *it->second;
			if ( c.endpoint == Endpoint::Gdb ) { queue( LUCID_CHANNEL_GDB, std::move( e.bytes ) ); break; }
			if ( c.endpoint == Endpoint::Socket ) {
				c.pending.insert( c.pending.end(), e.bytes.begin(), e.bytes.end() );
				flushSocket( c );
				break;
			}
			if ( c.endpoint == Endpoint::Console ) {
				// (typed: a program reading its input through dcload has it first)
				if ( !pendingFile.empty() ) {
					typed.insert( typed.end(), e.bytes.begin(), e.bytes.end() );
					std::vector<uint8_t> answer;
					if ( files.handle( pendingFile, answer ) ) { queue( LUCID_CHANNEL_FILE, std::move( answer ) ); pendingFile.clear(); }
				} else {
					queue( LUCID_CHANNEL_CONSOLE, std::move( e.bytes ) );
				}
				break;
			}
			// control: lines, and after some commands that many bytes
			size_t at = 0;
			while ( at < e.bytes.size() ) {
				if ( c.expecting ) {
					const size_t n = std::min( c.expecting, e.bytes.size() - at );
					c.payload.insert( c.payload.end(), e.bytes.begin() + (long) at, e.bytes.begin() + (long) ( at + n ) );
					c.expecting -= n;
					at += n;
					if ( !c.expecting ) onControlCommand( c, c.command, std::move( c.payload ), now );
					continue;
				}
				const char ch = (char) e.bytes[at++];
				if ( ch == '\n' ) {
					std::string line;
					line.swap( c.line );
					if ( !line.empty() && line.back() == '\r' ) line.pop_back();
					onControlLine( c, line, now );
				} else {
					c.line += ch;
				}
			}
		} break;
	}
}

void Daemon::onControlLine( Client& c, const std::string& line, uint32_t now ) {
	// "push <name> <bytes>", "run <name> <bytes>" or "write <address> <bytes>": the bytes follow
	if ( line.rfind( "push ", 0 ) == 0 || line.rfind( "run ", 0 ) == 0 || line.rfind( "write ", 0 ) == 0 ) {
		const size_t space = line.rfind( ' ' ), name = line.find( ' ' ) + 1;
		const std::string size = line.substr( space + 1 );
		if ( space <= name || size.empty() || size.find_first_not_of( "0123456789" ) != std::string::npos ) { reply( c.id, "error push|run <name> <bytes>, then the bytes" ); return; }
		c.command = line.substr( 0, space );
		c.expecting = std::stoul( size );
		c.payload.clear();
		if ( !c.expecting ) onControlCommand( c, c.command, {}, now );
		return;
	}
	onControlCommand( c, line, {}, now );
}

void Daemon::onControlCommand( Client& c, const std::string& command, std::vector<uint8_t> payload, uint32_t now ) {
	const bool ready = lucid_link_ready( &link );
	if ( command.rfind( "push ", 0 ) == 0 || command.rfind( "run ", 0 ) == 0 ) {
		if ( push ) { reply( c.id, "error a push is already going" ); return; }
		auto p = std::make_unique<Push>();
		std::string error;
		if ( !readElf( payload, p->program, error ) ) { reply( c.id, "error " + error ); return; }
		p->client = c.id;
		p->name = command.substr( command.find( ' ' ) + 1 );
		p->run = command[0] == 'r';
		p->deadline = now + 60000;
		push = std::move( p );
		// (the stub takes it; a lucid program is asked to go back to it first, any other is rebooted out of)
		if ( ready && link.peer.role == LUCID_ROLE_STUB && !programRunning ) startUpload( now );
		else if ( ready && link.peer.role == LUCID_ROLE_STUB ) reboot( now );
		else if ( ready && link.peer.role == LUCID_ROLE_PROGRAM ) queue( LUCID_CHANNEL_CONTROL, { LUCID_CONTROL_EXIT } );
		return;
	}
	if ( command == "status" ) {
		std::string s = "ok connected=" + std::string( ready ? "1" : "0" );
		if ( ready ) s += std::string( " role=" ) + roleName( link.peer.role ) + " name=" + link.peer.name + " window=" + std::to_string( link.window ) + " payload=" + std::to_string( link.max_payload );
		s += " errors=" + std::to_string( link.errors ) + " timeouts=" + std::to_string( link.timeouts ) + " resends=" + std::to_string( link.fastResends );
		std::string ports;
		for ( auto& [ port, f ] : forwards ) ports += ( ports.empty() ? "" : "," ) + std::to_string( port );
		if ( !ports.empty() ) s += " ports=" + ports;
		reply( c.id, s );
	} else if ( command == "reboot" || command == "exit" ) {
		if ( !ready ) { reply( c.id, "error no console" ); return; }
		// (a program not lucid's, asked to exit: the stub reboots out of it)
		if ( command == "reboot" || ( link.peer.role == LUCID_ROLE_STUB && programRunning ) ) reboot( now );
		else queue( LUCID_CHANNEL_CONTROL, { LUCID_CONTROL_EXIT } );
		reply( c.id, "ok" );
	} else if ( command == "ping" ) {
		if ( !ready ) { reply( c.id, "error no console" ); return; }
		pingClient = c.id;
		pingSent = now;
		Writer w;
		w.u8( LUCID_CONTROL_PING ).u32( now );
		queue( LUCID_CHANNEL_CONTROL, std::move( w.bytes ) );
	} else if ( command.rfind( "read ", 0 ) == 0 || command.rfind( "write ", 0 ) == 0 ) {
		// "read <address> <size>"; "write <address>" with its bytes
		const bool reading = command[0] == 'r';
		char* end = nullptr;
		const uint32_t address = (uint32_t) std::strtoul( command.c_str() + ( reading ? 5 : 6 ), &end, 0 );
		const uint32_t size = reading ? (uint32_t) std::strtoul( end, nullptr, 0 ) : (uint32_t) payload.size();
		if ( !size || size > ( 16u << 20 ) ) { reply( c.id, "error read <address> <size, up to 16 MB>; write <address> <bytes>, then them" ); return; }
		if ( !ready ) { reply( c.id, "error no console" ); return; }
		if ( link.peer.role == LUCID_ROLE_STUB && programRunning ) { reply( c.id, "error a program not lucid's runs: nothing to read or write memory while it does (GDB can)" ); return; }
		if ( memoryClient ) { reply( c.id, "error a memory read or write is already going" ); return; }
		memoryClient = c.id;
		memoryRead = reading;
		memoryDeadline = now + 10000 + size / 40; // (the link's 78 KB/s, and room)
		Writer w;
		if ( reading ) w.u8( LUCID_CONTROL_PEEK ).u32( address ).u32( size );
		else w.u32( address ).raw( payload.data(), payload.size() );
		queue( reading ? LUCID_CHANNEL_CONTROL : LUCID_CHANNEL_MEMORY, std::move( w.bytes ) );
	} else if ( command.rfind( "profile ", 0 ) == 0 ) {
		// "profile <seconds> [<samples a second>]"
		unsigned seconds = 0, rate = 1000;
		if ( std::sscanf( command.c_str() + 8, "%u %u", &seconds, &rate ) < 1 || !seconds || !rate || rate > 20000 ) { reply( c.id, "error profile <seconds> [<samples a second, up to 20000>]" ); return; }
		if ( !ready || link.peer.role != LUCID_ROLE_PROGRAM ) { reply( c.id, "error no lucid program to profile" ); return; }
		if ( profileClient ) { reply( c.id, "error a profile is already going" ); return; }
		profileClient = c.id;
		profileSamples.clear();
		profileRate = rate;
		profileStopAt = now + seconds * 1000;
		profileEndBy = 0;
		Writer w;
		w.u8( LUCID_CONTROL_PROFILE ).u32( rate );
		queue( LUCID_CHANNEL_CONTROL, std::move( w.bytes ) );
	} else if ( command == "shot" ) {
		if ( !ready || link.peer.role != LUCID_ROLE_PROGRAM ) { reply( c.id, "error no program to take it" ); return; }
		shotClient = c.id;
		shotDeadline = now + 120000;
		queue( LUCID_CHANNEL_CONTROL, { LUCID_CONTROL_SHOT, 0, (uint8_t) LUCID_UNPACKS } ); // (as displayed; packed if the program will)
	} else if ( command == "log" ) {
		reply( c.id, "ok" );
		os::sendAll( c.socket, recent.data(), recent.size() );
		c.logStream = true;
	} else {
		reply( c.id, "error commands: push|run <name> <bytes>, status, reboot, exit, ping, shot, log, profile <seconds> [<rate>], read <address> <size>, write <address> <bytes>" );
	}
}

void Daemon::startUpload( uint32_t now ) {
	push->uploading = true;
	push->deadline = now + 600000; // (a 3 MB program at 78 KB/s is under a minute; slower links, longer)
	// (packed with what both ends have, each record with whichever packs it smallest; over a network adapter not LZMA, which the console
	// unpacks slower than the network brings it: there LZ4 is the quickest, by several times)
	uint32_t methods = link.peer.capabilities & packMethods();
	if ( options.transport.rfind( "udp", 0 ) == 0 ) methods &= ~( 1u << LUCID_PACK_LZMA );
	size_t sent = 0;
	for ( auto& m : uploadMessages( push->program, lucid_link_payload( &link ), push->name, true, methods ) ) {
		sent += m.size();
		queue( LUCID_CHANNEL_UPLOAD, std::move( m ) );
	}
	say( "uploading " + push->name + " (" + std::to_string( push->program.bytes ) + " bytes" + ( methods ? ", " + std::to_string( sent ) + " packed" : "" ) + ")" );
}

void Daemon::finishPush( bool ok, const std::string& text ) {
	if ( !push ) return;
	say( std::string( ok ? "pushed " : "push failed: " ) + push->name + ( text.empty() ? "" : ": " + text ) );
	if ( push->client ) reply( push->client, ( ok ? "ok " : "error " ) + text );
	// (a run's client: from here the program's log, then its end)
	if ( ok ) functions = std::move( push->program.functions );
	if ( ok && push->run && push->client ) {
		if ( runClient ) endRun( "E another program was run" );
		runClient = push->client;
		runEndBy = 0;
	}
	push.reset();
}

// a profile's end: its samples counted by function (the pushed program's), the most first, as the client's answer: "ok <bytes>", then them
void Daemon::endProfile( uint32_t taken, uint32_t lost ) {
	if ( !profileClient ) return;
	std::map<std::string, uint32_t> counts;
	for ( const uint32_t pc : profileSamples ) {
		std::string name = nameOf( functions, pc );
		name = name.empty() ? ( ( pc & 0x1FFFFFFF ) < 0x0C010000 ? "(the BIOS or the stub)" : "(no function known)" ) : name.substr( 0, name.rfind( '+' ) );
		++counts[name];
	}
	std::vector<std::pair<uint32_t, std::string>> rows;
	for ( auto& [ name, n ] : counts ) rows.push_back( { n, name } );
	std::sort( rows.begin(), rows.end(), []( const auto& a, const auto& b ) { return a.first != b.first ? a.first > b.first : a.second < b.second; } );
	char line[160];
	std::snprintf( line, sizeof( line ), "%u samples at %u a second (%u lost)%s\n", (unsigned) profileSamples.size(), (unsigned) profileRate, (unsigned) lost,
	               functions.empty() ? ", no functions known: the program was not pushed by this daemon, or was stripped" : "" );
	std::string text = line;
	(void) taken;
	for ( size_t i = 0; i < rows.size() && i < 40; ++i ) {
		std::snprintf( line, sizeof( line ), "%6.1f %% %8u  ", 100.0 * rows[i].first / std::max<size_t>( profileSamples.size(), 1 ), (unsigned) rows[i].first );
		text += line + rows[i].second + "\n";
	}
	if ( rows.size() > 40 ) text += "(" + std::to_string( rows.size() - 40 ) + " more)\n";
	const std::vector<uint8_t> bytes( text.begin(), text.end() );
	reply( profileClient, "ok " + std::to_string( bytes.size() ), &bytes );
	profileClient = 0;
	profileEndBy = 0;
}

// a program's port, listened on here (the same number, on the --listen address): each client one of its connections
void Daemon::forward( uint16_t port ) {
	std::string error;
	auto f = std::make_unique<Forward>();
	f->listener = os::listenTcp( options.listen, port, error );
	if ( f->listener == os::BAD_SOCKET ) { say( "the program's port " + std::to_string( port ) + " can't be listened on here: " + error ); return; }
	const os::socket_t listener = f->listener;
	f->acceptor = std::thread( [this, listener, port] {
		for ( ;; ) {
			const auto s = os::acceptTcp( listener );
			if ( s == os::BAD_SOCKET ) return;
			if ( !running ) { os::closeSocket( s ); return; }
			Event e{ Event::Accept };
			e.endpoint = Endpoint::Socket;
			e.socket = s;
			e.port = port;
			post( std::move( e ) );
		}
	} );
	forwards[port] = std::move( f );
	say( "the program listens on " + std::to_string( port ) + " (here: " + options.listen + ":" + std::to_string( port ) + ")" );
}

// (the program's ports closed here, and their clients)
void Daemon::stopForwards() {
	for ( auto& [ port, f ] : forwards ) {
		os::shutdownSocket( f->listener );
		os::closeSocket( f->listener );
		if ( f->acceptor.joinable() ) f->acceptor.join();
	}
	forwards.clear();
	for ( auto& [ id, c ] : clients )
		if ( c->endpoint == Endpoint::Socket ) {
			c->connection = 0;
			os::shutdownSocket( c->socket );
		}
}

// what a port's client sent, to the program as far as its credit goes
void Daemon::flushSocket( Client& c ) {
	const size_t most = lucid_link_payload( &link ) - 3;
	while ( c.connection && c.credit && !c.pending.empty() ) {
		const size_t n = std::min( { (size_t) c.credit, most, c.pending.size() } );
		Writer w;
		w.u8( LUCID_SOCKET_DATA ).u16( c.connection ).raw( c.pending.data(), n );
		queue( LUCID_CHANNEL_SOCKET, std::move( w.bytes ) );
		c.pending.erase( c.pending.begin(), c.pending.begin() + (long) n );
		c.credit -= (uint32_t) n;
	}
}

Daemon::Client* Daemon::socketClient( uint16_t connection ) {
	if ( !connection ) return nullptr;
	for ( auto& [ id, c ] : clients )
		if ( c->endpoint == Endpoint::Socket && c->connection == connection ) return c.get();
	return nullptr;
}

// a run's end: "X <code>", or "E <why>" if lucid can't say; its client let go
void Daemon::endRun( const std::string& line ) {
	if ( !runClient ) return;
	reply( runClient, line );
	if ( clients.count( runClient ) ) os::shutdownSocket( clients[runClient]->socket );
	runClient = 0;
	runEndBy = 0;
}

void Daemon::checkDeadlines( uint32_t now ) {
	const auto passed = [now]( uint32_t at ) { return (int32_t) ( now - at ) >= 0; };
	if ( push && passed( push->deadline ) ) finishPush( false, push->uploading ? "the upload was not answered" : "no stub to take it (reboot the console, or exit the program)" );
	if ( shotClient && passed( shotDeadline ) ) { reply( shotClient, "error no shot came" ); shotClient = 0; }
	if ( pingClient && passed( pingSent + 5000 ) ) { reply( pingClient, "error no answer" ); pingClient = 0; }
	if ( runClient && runEndBy && passed( runEndBy ) ) endRun( "E the console started again without the program saying it ended" );
	if ( memoryClient && passed( memoryDeadline ) ) { reply( memoryClient, "error the console did not answer" ); memoryClient = 0; }
	if ( profileClient && profileStopAt && passed( profileStopAt ) ) {
		profileStopAt = 0;
		profileEndBy = now + 10000;
		Writer w;
		w.u8( LUCID_CONTROL_PROFILE ).u32( 0 );
		queue( LUCID_CHANNEL_CONTROL, std::move( w.bytes ) );
	}
	if ( profileClient && profileEndBy && passed( profileEndBy ) ) {
		reply( profileClient, "error the program did not say its profile ended" );
		profileClient = 0;
	}
	// (a reboot gone out, and a moment for it to be sent again if it was lost)
	if ( rebootSent && outgoing.empty() && passed( rebootSent + 500 ) ) {
		rebootSent = 0;
		incoming.clear();
		files.closeAll();
		pendingFile.clear();
		programRunning = false;
		startLink( now );
	}
}

} // namespace lucid
