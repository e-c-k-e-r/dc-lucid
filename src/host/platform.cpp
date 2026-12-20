#include "platform.h"

#include <chrono>
#include <cstring>

#ifdef _WIN32
#include <winsock2.h>
#include <ws2tcpip.h>
#include <fcntl.h>
#include <io.h>
#include <cstdio>
#else
#include <arpa/inet.h>
#include <netdb.h>
#include <netinet/in.h>
#include <netinet/tcp.h>
#include <sys/socket.h>
#include <unistd.h>
#endif

namespace lucid {
namespace os {

bool startup() {
#ifdef _WIN32
	WSADATA data;
	return WSAStartup( MAKEWORD( 2, 2 ), &data ) == 0;
#else
	return true;
#endif
}

void binaryStdio() {
#ifdef _WIN32
	_setmode( _fileno( stdin ), _O_BINARY );
	_setmode( _fileno( stdout ), _O_BINARY );
#endif
}

uint32_t millis() {
	using namespace std::chrono;
	return (uint32_t) duration_cast<milliseconds>( steady_clock::now().time_since_epoch() ).count();
}

static bool resolve( const std::string& host, uint16_t port, sockaddr_in& address, std::string& error ) {
	std::memset( &address, 0, sizeof( address ) );
	address.sin_family = AF_INET;
	address.sin_port = htons( port );
	if ( inet_pton( AF_INET, host.c_str(), &address.sin_addr ) == 1 ) return true;
	addrinfo hints{}, *found = nullptr;
	hints.ai_family = AF_INET;
	hints.ai_socktype = SOCK_STREAM;
	if ( getaddrinfo( host.c_str(), nullptr, &hints, &found ) != 0 || !found ) {
		error = "cannot resolve " + host;
		return false;
	}
	address.sin_addr = ( (sockaddr_in*) found->ai_addr )->sin_addr;
	freeaddrinfo( found );
	return true;
}

static void noDelay( socket_t s ) {
	int one = 1;
	setsockopt( (decltype( ::socket( 0, 0, 0 ) )) s, IPPROTO_TCP, TCP_NODELAY, (const char*) &one, sizeof( one ) );
}

socket_t listenTcp( const std::string& host, uint16_t port, std::string& error, uint16_t* boundPort ) {
	sockaddr_in address;
	if ( !resolve( host, port, address, error ) ) return BAD_SOCKET;
	auto s = ::socket( AF_INET, SOCK_STREAM, 0 );
	if ( (socket_t) s == BAD_SOCKET ) { error = "socket()"; return BAD_SOCKET; }
	int one = 1;
	setsockopt( s, SOL_SOCKET, SO_REUSEADDR, (const char*) &one, sizeof( one ) );
	if ( bind( s, (sockaddr*) &address, sizeof( address ) ) != 0 || listen( s, 4 ) != 0 ) {
		error = "cannot listen on " + host + ":" + std::to_string( port );
		closeSocket( (socket_t) s );
		return BAD_SOCKET;
	}
	if ( boundPort ) {
		sockaddr_in bound{};
		socklen_t size = sizeof( bound );
		getsockname( s, (sockaddr*) &bound, &size );
		*boundPort = ntohs( bound.sin_port );
	}
	return (socket_t) s;
}

socket_t acceptTcp( socket_t listener ) {
	auto s = ::accept( (decltype( ::socket( 0, 0, 0 ) )) listener, nullptr, nullptr );
	if ( (socket_t) s == BAD_SOCKET ) return BAD_SOCKET;
	noDelay( (socket_t) s );
	return (socket_t) s;
}

socket_t connectTcp( const std::string& host, uint16_t port, std::string& error ) {
	sockaddr_in address;
	if ( !resolve( host, port, address, error ) ) return BAD_SOCKET;
	auto s = ::socket( AF_INET, SOCK_STREAM, 0 );
	if ( (socket_t) s == BAD_SOCKET ) { error = "socket()"; return BAD_SOCKET; }
	if ( connect( s, (sockaddr*) &address, sizeof( address ) ) != 0 ) {
		error = "cannot connect to " + host + ":" + std::to_string( port );
		closeSocket( (socket_t) s );
		return BAD_SOCKET;
	}
	noDelay( (socket_t) s );
	return (socket_t) s;
}

bool sendAll( socket_t s, const void* data, size_t size ) {
	const char* p = (const char*) data;
	while ( size ) {
#ifdef _WIN32
		const int n = ::send( (SOCKET) s, p, (int) size, 0 );
#else
		const ssize_t n = ::send( (int) s, p, size, MSG_NOSIGNAL );
#endif
		if ( n <= 0 ) return false;
		p += n;
		size -= (size_t) n;
	}
	return true;
}

long receive( socket_t s, void* data, size_t size ) {
#ifdef _WIN32
	return ::recv( (SOCKET) s, (char*) data, (int) size, 0 );
#else
	return (long) ::recv( (int) s, data, size, 0 );
#endif
}

void shutdownSocket( socket_t s ) {
#ifdef _WIN32
	::shutdown( (SOCKET) s, SD_BOTH );
#else
	::shutdown( (int) s, SHUT_RDWR );
#endif
}

void closeSocket( socket_t s ) {
	if ( s == BAD_SOCKET ) return;
#ifdef _WIN32
	::closesocket( (SOCKET) s );
#else
	::close( (int) s );
#endif
}

bool splitAddress( const std::string& text, std::string& host, uint16_t& port ) {
	const size_t colon = text.rfind( ':' );
	const std::string number = colon == std::string::npos ? text : text.substr( colon + 1 );
	host = colon == std::string::npos || colon == 0 ? "127.0.0.1" : text.substr( 0, colon );
	if ( number.empty() || number.find_first_not_of( "0123456789" ) != std::string::npos ) return false;
	const unsigned long value = std::stoul( number );
	if ( value > 65535 ) return false;
	port = (uint16_t) value;
	return true;
}

} // namespace os

// a TCP connection as the transport (a serial port served over the network, a console with a network adapter later)
struct TcpTransport : Transport {
	os::socket_t s;
	std::string name;
	TcpTransport( os::socket_t s, std::string name ) : s( s ), name( std::move( name ) ) {}
	~TcpTransport() override { os::closeSocket( s ); }
	long read( uint8_t* data, size_t size ) override {
		const long n = os::receive( s, data, size );
		return n > 0 ? n : -1;
	}
	bool write( const uint8_t* data, size_t size ) override { return os::sendAll( s, data, size ); }
	void close() override { os::shutdownSocket( s ); }
	std::string describe() const override { return name; }
};

std::unique_ptr<Transport> openSerial( const std::string& path, uint32_t baud, std::string& error );

std::unique_ptr<Transport> openTransport( const std::string& spec, uint32_t baud, std::string& error ) {
	if ( spec.rfind( "tcp:", 0 ) == 0 ) {
		std::string host;
		uint16_t port;
		if ( !os::splitAddress( spec.substr( 4 ), host, port ) ) { error = "not host:port: " + spec; return nullptr; }
		const auto s = os::connectTcp( host, port, error );
		if ( s == os::BAD_SOCKET ) return nullptr;
		return std::make_unique<TcpTransport>( s, spec );
	}
	return openSerial( spec, baud, error );
}

} // namespace lucid
