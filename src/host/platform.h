// what the PC's tools need of the OS: sockets, a clock, and transports (a serial port, a pty, a TCP connection)
#pragma once

#include <cstddef>
#include <cstdint>
#include <memory>
#include <string>

namespace lucid {
namespace os {
	using socket_t = intptr_t;
	constexpr socket_t BAD_SOCKET = -1;

	bool startup();
	// stdin and stdout as bytes (Windows: not text, whose newlines it would change)
	void binaryStdio();
	uint32_t millis();
	// listening on host:port (port 0: any; boundPort says which)
	socket_t listenTcp( const std::string& host, uint16_t port, std::string& error, uint16_t* boundPort = nullptr );
	socket_t acceptTcp( socket_t listener );
	socket_t connectTcp( const std::string& host, uint16_t port, std::string& error );
	bool sendAll( socket_t s, const void* data, size_t size );
	// what arrived (0: closed, < 0: an error)
	long receive( socket_t s, void* data, size_t size );
	// (wakes a thread blocked in receive or accept on it)
	void shutdownSocket( socket_t s );
	void closeSocket( socket_t s );
	// "host:port" (or ":port", "port"): host defaults to 127.0.0.1
	bool splitAddress( const std::string& text, std::string& host, uint16_t& port );
} // namespace os

// bytes to and from the console
struct Transport {
	virtual ~Transport() = default;
	// blocking until something arrives: what did (0: nothing yet, try again; < 0: it is gone)
	virtual long read( uint8_t* data, size_t size ) = 0;
	virtual bool write( const uint8_t* data, size_t size ) = 0;
	// (wakes a reader)
	virtual void close() = 0;
	virtual std::string describe() const = 0;
};
// "tcp:host:port", "udp" (a console's network adapter, found by its broadcasts) or "udp:host" (that console), or a serial device
// (/dev/ttyUSB0, a pty's /dev/pts/N, COM5) at `baud`
std::unique_ptr<Transport> openTransport( const std::string& spec, uint32_t baud, std::string& error );
} // namespace lucid
