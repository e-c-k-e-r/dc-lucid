// dcload's syscalls as the PC answers them: files and directories under a root (a path never leaves it), the program's output (handles 1
// and 2) and its input (handle 0)
#pragma once

#include <cstdint>
#include <functional>
#include <map>
#include <string>
#include <vector>

namespace lucid {

struct FileServer {
	struct Hooks {
		std::function<void( const uint8_t*, size_t )> output;   // what is written to handles 1 and 2
		std::function<size_t( uint8_t*, size_t )> input;        // what was typed, up to a size (0: nothing yet)
	};

	FileServer( std::string root, Hooks hooks );
	~FileServer();
	// a request's reply; false: it waits for input (a read of handle 0 with nothing typed): ask again when there is
	bool handle( const std::vector<uint8_t>& request, std::vector<uint8_t>& reply );
	// (the program that had them is gone)
	void closeAll();
	const std::string& root() const { return rootPath; }

private:
	std::string rootPath, cwd;
	Hooks hooks;
	std::map<int32_t, int> files;
	struct Directory { std::vector<std::string> names; size_t at = 0; };
	std::map<int32_t, Directory> directories;
	int32_t next = 3;
	// a console path under the root: false if it would leave it
	bool resolve( const std::string& path, std::string& out ) const;
};

} // namespace lucid
