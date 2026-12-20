// the PC's end: the transport to the console, the link over it, and what is offered on TCP: a control port (push, reboot, exit, status,
// ping, shot, log), the console's lines, GDB. Files under a root answer the console's dcload syscalls
#pragma once

#include "files.h"
#include "platform.h"
#include "program.h"

#include <lucid/core.h>

#include <atomic>
#include <condition_variable>
#include <deque>
#include <map>
#include <memory>
#include <mutex>
#include <string>
#include <thread>
#include <vector>

namespace lucid {

struct Options {
	std::string transport;     // a serial device, a pty, or tcp:host:port
	uint32_t baud = 781250;
	std::string root = ".";    // what the console's /pc is
	std::string listen = "127.0.0.1";
	uint16_t controlPort = 7770, consolePort = 7771, gdbPort = 7772; // (0: any, for tests)
	std::string logFile;
	bool echo = true;          // the console's log on stdout
	uint32_t rto = 250;        // ms before frames are sent again
};

class Daemon {
public:
	explicit Daemon( Options options );
	~Daemon();
	bool start( std::string& error );
	// until stop()
	void run();
	void stop();
	uint16_t boundControl = 0, boundConsole = 0, boundGdb = 0;

private:
	enum class Endpoint { Control, Console, Gdb, Socket };
	struct Client {
		int id;
		Endpoint endpoint;
		os::socket_t socket;
		std::thread reader;
		std::string line;           // (control: what came of a line)
		size_t expecting = 0;       // (control: bytes still to come after a command, and the command)
		std::vector<uint8_t> payload;
		std::string command;
		bool logStream = false;
		// (a client of a program's port: its number to the program, 0 once it is over there; what it may yet send, and what waits)
		uint16_t connection = 0, port = 0;
		uint32_t credit = 0;
		std::vector<uint8_t> pending;
	};
	struct Event {
		enum Kind { Bytes, TransportGone, Accept, ClientBytes, ClientGone } kind;
		int client = -1;
		Endpoint endpoint = Endpoint::Control;
		os::socket_t socket = os::BAD_SOCKET;
		uint16_t port = 0;
		std::vector<uint8_t> bytes;
	};
	// a program's port, listened on here
	struct Forward {
		os::socket_t listener = os::BAD_SOCKET;
		std::thread acceptor;
	};
	std::map<uint16_t, std::unique_ptr<Forward>> forwards;
	uint16_t nextConnection = 0;
	void forward( uint16_t port );
	void stopForwards();
	void flushSocket( Client& c );
	Client* socketClient( uint16_t connection );
	struct Outgoing { std::vector<uint8_t> bytes; size_t at = 0; };

	Options options;
	FileServer files;
	lucid_link link;
	std::atomic<bool> running{ false };
	uint32_t session = 0;

	std::mutex eventsMutex;
	std::condition_variable eventsWake;
	std::deque<Event> events;
	void post( Event event );

	std::mutex transportMutex;
	std::unique_ptr<Transport> transport;
	std::thread transportThread;
	void readTransport();

	os::socket_t listeners[3] = { os::BAD_SOCKET, os::BAD_SOCKET, os::BAD_SOCKET };
	std::thread acceptors[3];
	std::map<int, std::unique_ptr<Client>> clients;
	int nextClient = 1;

	// what goes to the console, a queue a channel, a frame from each in turn
	std::map<uint8_t, std::deque<Outgoing>> outgoing;
	uint8_t turn = 0;
	void queue( uint8_t channel, std::vector<uint8_t> bytes );
	void pump( uint32_t now );
	// what came of a message on a channel
	std::map<uint8_t, std::vector<uint8_t>> incoming;

	// what is waited for
	struct Push { int client = 0; Program program; std::string name; bool uploading = false, run = false; uint32_t deadline = 0; };
	std::unique_ptr<Push> push;
	int shotClient = 0, pingClient = 0;
	// (a run's client: given the log, framed, and how the program ended; by when the stub, back, should have said that it did)
	int runClient = 0;
	uint32_t runEndBy = 0;
	// (a profile's client, its samples so far, when to stop it, and by when its end should be told)
	// (a memory read's or write's client, and by when it should be answered)
	int memoryClient = 0;
	bool memoryRead = false;
	uint32_t memoryDeadline = 0;
	int profileClient = 0;
	std::vector<uint32_t> profileSamples;
	uint32_t profileRate = 0, profileStopAt = 0, profileEndBy = 0;
	void endProfile( uint32_t taken, uint32_t lost );
	bool programRunning = false; // (under the stub: a program that is not lucid's, which only a reboot stops)
	uint32_t pingSent = 0, shotDeadline = 0;
	uint32_t rebootSent = 0; // (a reboot asked for, when; 0 none: once it has gone out, the session is over)
	std::vector<uint8_t> pendingFile; // (a read of the console's input, waiting for it)
	std::vector<uint8_t> typed;

	void onEvent( Event& event, uint32_t now );
	void onControlLine( Client& client, const std::string& line, uint32_t now );
	void onControlCommand( Client& client, const std::string& command, std::vector<uint8_t> payload, uint32_t now );
	void startUpload( uint32_t now );
	void startLink( uint32_t now );
	void reboot( uint32_t now );
	void finishPush( bool ok, const std::string& text );
	void endRun( const std::string& line );
	void reply( int client, const std::string& text, const std::vector<uint8_t>* data = nullptr );
	void dropClient( int id );
	void log( const uint8_t* data, size_t size );
	void say( const std::string& text );
	void checkDeadlines( uint32_t now );

	// the link's
	static void onWrite( void* user, const uint8_t* bytes, size_t size );
	static int onReceive( void* user, uint8_t channel, uint8_t flags, const uint8_t* data, size_t size );
	static void onSession( void* user, const lucid_hello* peer );
	void receive( uint8_t channel, uint8_t flags, const uint8_t* data, size_t size );
	void message( uint8_t channel, std::vector<uint8_t> bytes );
	void sessionStarted( const lucid_hello& peer );
	FILE* logFile = nullptr;
	std::string recent; // (the log's last lines, for a client that comes after them)
	// (the last program pushed: its functions, to name the addresses of a crash in the log; the log's line so far, and a stack trace's)
	std::vector<Symbol> functions;
	std::string logLine;
	bool inTrace = false;
	std::vector<uint32_t> trace;
	void out( const uint8_t* data, size_t size );
	void note( const std::string& text );
	void nameLine( const std::string& line );
};

} // namespace lucid
