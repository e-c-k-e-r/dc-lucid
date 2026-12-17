// a serial port as the transport: raw 8N1 at any baud (Linux: termios2, so 781,250 and 1,562,500 can be asked for; Windows: the driver takes
// the number), no flow control. A pty (Flycast's serial port) is one too
#include "platform.h"

#include <cstdio>
#include <cstring>

#ifdef _WIN32
#include <windows.h>
#else
#include <asm/termbits.h> // (not <termios.h>: termios2 and its BOTHER)
#include <cerrno>
#include <fcntl.h>
#include <sys/ioctl.h>
#include <unistd.h>
#endif

namespace lucid {

#ifdef _WIN32

// overlapped I/O: a read waiting for bytes does not hold up a write
struct SerialTransport : Transport {
	HANDLE handle;
	HANDLE readEvent, writeEvent, stopEvent;
	std::string name;
	SerialTransport( HANDLE h, std::string name ) : handle( h ), name( std::move( name ) ) {
		readEvent = CreateEventA( nullptr, TRUE, FALSE, nullptr );
		writeEvent = CreateEventA( nullptr, TRUE, FALSE, nullptr );
		stopEvent = CreateEventA( nullptr, TRUE, FALSE, nullptr );
	}
	~SerialTransport() override {
		CloseHandle( handle );
		CloseHandle( readEvent );
		CloseHandle( writeEvent );
		CloseHandle( stopEvent );
	}
	long read( uint8_t* data, size_t size ) override {
		OVERLAPPED o{};
		o.hEvent = readEvent;
		ResetEvent( readEvent );
		DWORD got = 0;
		if ( !ReadFile( handle, data, (DWORD) size, &got, &o ) ) {
			if ( GetLastError() != ERROR_IO_PENDING ) return -1;
			HANDLE waits[2] = { readEvent, stopEvent };
			const DWORD which = WaitForMultipleObjects( 2, waits, FALSE, INFINITE );
			if ( which != WAIT_OBJECT_0 ) { CancelIo( handle ); return -1; }
			if ( !GetOverlappedResult( handle, &o, &got, FALSE ) ) return -1;
		}
		return (long) got;
	}
	bool write( const uint8_t* data, size_t size ) override {
		OVERLAPPED o{};
		o.hEvent = writeEvent;
		ResetEvent( writeEvent );
		DWORD put = 0;
		if ( !WriteFile( handle, data, (DWORD) size, &put, &o ) ) {
			if ( GetLastError() != ERROR_IO_PENDING ) return false;
			if ( !GetOverlappedResult( handle, &o, &put, TRUE ) ) return false;
		}
		return put == size;
	}
	void close() override { SetEvent( stopEvent ); }
	std::string describe() const override { return name; }
};

std::unique_ptr<Transport> openSerial( const std::string& path, uint32_t baud, std::string& error ) {
	const std::string device = path.rfind( "\\\\.\\", 0 ) == 0 ? path : "\\\\.\\" + path;
	HANDLE h = CreateFileA( device.c_str(), GENERIC_READ | GENERIC_WRITE, 0, nullptr, OPEN_EXISTING, FILE_FLAG_OVERLAPPED, nullptr );
	if ( h == INVALID_HANDLE_VALUE ) { error = "cannot open " + path; return nullptr; }
	DCB dcb{};
	dcb.DCBlength = sizeof( dcb );
	GetCommState( h, &dcb );
	dcb.BaudRate = baud;
	dcb.ByteSize = 8;
	dcb.Parity = NOPARITY;
	dcb.StopBits = ONESTOPBIT;
	dcb.fBinary = TRUE;
	dcb.fParity = FALSE;
	dcb.fOutxCtsFlow = FALSE;
	dcb.fOutxDsrFlow = FALSE;
	dcb.fDtrControl = DTR_CONTROL_ENABLE;
	dcb.fRtsControl = RTS_CONTROL_ENABLE;
	dcb.fOutX = FALSE;
	dcb.fInX = FALSE;
	if ( !SetCommState( h, &dcb ) ) { CloseHandle( h ); error = "cannot set " + path + " to " + std::to_string( baud ) + " baud"; return nullptr; }
	// (a read returns as soon as something came)
	COMMTIMEOUTS t{};
	t.ReadIntervalTimeout = MAXDWORD;
	t.ReadTotalTimeoutMultiplier = MAXDWORD;
	t.ReadTotalTimeoutConstant = MAXDWORD - 1;
	SetCommTimeouts( h, &t );
	PurgeComm( h, PURGE_RXCLEAR | PURGE_TXCLEAR );
	std::fprintf( stderr, "lucid: %s at %u baud (an FTDI cable: set its latency timer to 1 ms in the port's advanced settings)\n", path.c_str(), baud );
	return std::make_unique<SerialTransport>( h, path );
}

#else

struct SerialTransport : Transport {
	int fd;
	int stop[2] = { -1, -1 }; // (a pipe that wakes the reader)
	std::string name;
	SerialTransport( int fd, std::string name ) : fd( fd ), name( std::move( name ) ) {
		if ( pipe( stop ) != 0 ) stop[0] = stop[1] = -1;
	}
	~SerialTransport() override {
		::close( fd );
		if ( stop[0] >= 0 ) { ::close( stop[0] ); ::close( stop[1] ); }
	}
	long read( uint8_t* data, size_t size ) override {
		for ( ;; ) {
			fd_set set;
			FD_ZERO( &set );
			FD_SET( fd, &set );
			if ( stop[0] >= 0 ) FD_SET( stop[0], &set );
			const int top = ( fd > stop[0] ? fd : stop[0] ) + 1;
			if ( select( top, &set, nullptr, nullptr, nullptr ) < 0 ) {
				if ( errno == EINTR ) continue;
				return -1;
			}
			if ( stop[0] >= 0 && FD_ISSET( stop[0], &set ) ) return -1;
			const ssize_t n = ::read( fd, data, size );
			if ( n < 0 && ( errno == EINTR || errno == EAGAIN ) ) continue;
			// (a pty whose other end is not open yet reads as EIO: nothing yet)
			if ( n < 0 && errno == EIO ) { usleep( 50000 ); continue; }
			return n > 0 ? (long) n : -1;
		}
	}
	bool write( const uint8_t* data, size_t size ) override {
		while ( size ) {
			const ssize_t n = ::write( fd, data, size );
			if ( n < 0 && ( errno == EINTR || errno == EAGAIN ) ) continue;
			if ( n <= 0 ) return false;
			data += n;
			size -= (size_t) n;
		}
		return true;
	}
	void close() override {
		if ( stop[1] >= 0 ) { const char c = 1; (void) !::write( stop[1], &c, 1 ); }
	}
	std::string describe() const override { return name; }
};

// an FTDI cable holds what it received up to 16 ms before passing it on: 1 ms is asked for (its sysfs file; root or the dialout rules may
// be needed)
static void lowLatency( const std::string& path ) {
	const size_t slash = path.rfind( '/' );
	const std::string tty = slash == std::string::npos ? path : path.substr( slash + 1 );
	if ( tty.rfind( "ttyUSB", 0 ) != 0 ) return;
	const std::string file = "/sys/bus/usb-serial/devices/" + tty + "/latency_timer";
	FILE* f = std::fopen( file.c_str(), "w" );
	if ( !f || std::fputs( "1", f ) < 0 ) std::fprintf( stderr, "lucid: could not set %s to 1 ms (as root: echo 1 > %s)\n", file.c_str(), file.c_str() );
	if ( f ) std::fclose( f );
}

std::unique_ptr<Transport> openSerial( const std::string& path, uint32_t baud, std::string& error ) {
	const int fd = ::open( path.c_str(), O_RDWR | O_NOCTTY );
	if ( fd < 0 ) { error = "cannot open " + path + ": " + std::strerror( errno ); return nullptr; }
	struct termios2 t;
	if ( ioctl( fd, TCGETS2, &t ) == 0 ) {
		t.c_iflag &= ~( IGNBRK | BRKINT | PARMRK | ISTRIP | INLCR | IGNCR | ICRNL | IXON | IXOFF | IXANY );
		t.c_oflag &= ~OPOST;
		t.c_lflag &= ~( ECHO | ECHONL | ICANON | ISIG | IEXTEN );
		t.c_cflag &= ~( CSIZE | PARENB | CSTOPB | CRTSCTS | CBAUD );
		t.c_cflag |= CS8 | CREAD | CLOCAL | BOTHER;
		t.c_ispeed = t.c_ospeed = baud;
		t.c_cc[VMIN] = 1;
		t.c_cc[VTIME] = 0;
		if ( ioctl( fd, TCSETS2, &t ) != 0 ) std::fprintf( stderr, "lucid: %s did not take %u baud: %s\n", path.c_str(), baud, std::strerror( errno ) );
	}
	lowLatency( path );
	return std::make_unique<SerialTransport>( fd, path );
}

#endif

} // namespace lucid
