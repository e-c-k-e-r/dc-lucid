#include "files.h"
#include "bytes.h"

#include <lucid/messages.h>

#include <cerrno>
#include <ctime>
#include <fcntl.h>
#include <filesystem>
#include <sys/stat.h>
#include <sys/types.h>
#include <utime.h>

#ifdef _WIN32
#include <io.h>
#define open _open
#define read _read
#define write _write
#define lseek _lseek
#define close _close
#define chmod _chmod
#else
#include <unistd.h>
#endif

namespace fs = std::filesystem;

namespace lucid {

FileServer::FileServer( std::string root, Hooks hooks ) : hooks( std::move( hooks ) ) {
	std::error_code e;
	rootPath = fs::weakly_canonical( fs::path( root ), e ).string();
	cwd = "/";
}

FileServer::~FileServer() { closeAll(); }

void FileServer::closeAll() {
	for ( auto& [ _, fd ] : files ) ::close( fd );
	files.clear();
	directories.clear();
	cwd = "/";
}

bool FileServer::resolve( const std::string& path, std::string& out ) const {
	// (a console path: absolute from the root, else from the directory it moved to; `..` may not climb out)
	fs::path p = !path.empty() && ( path[0] == '/' || path[0] == '\\' ) ? fs::path( path ) : fs::path( cwd ) / path;
	p = p.lexically_normal();
	fs::path inside;
	for ( const auto& part : p ) {
		if ( part == "/" || part == "\\" || part.empty() || part == "." ) continue;
		if ( part == ".." ) return false;
		inside /= part;
	}
	out = ( fs::path( rootPath ) / inside ).string();
	return true;
}

// a host's stat as the console's 13 words
static void putStat( Writer& w, const struct stat& s ) {
	const int32_t words[LUCID_STAT_WORDS] = {
		(int32_t) s.st_dev, (int32_t) s.st_ino, (int32_t) s.st_mode, (int32_t) s.st_nlink, (int32_t) s.st_uid, (int32_t) s.st_gid,
		(int32_t) s.st_rdev, (int32_t) s.st_size, (int32_t) s.st_atime, (int32_t) s.st_mtime, (int32_t) s.st_ctime,
#ifdef _WIN32
		512, (int32_t) ( ( s.st_size + 511 ) / 512 ),
#else
		(int32_t) s.st_blksize, (int32_t) s.st_blocks,
#endif
	};
	for ( int32_t v : words ) w.i32( v );
}

static int hostFlags( int32_t f ) {
	int out = 0;
	switch ( f & 3 ) {
		case LUCID_O_WRONLY: out = O_WRONLY; break;
		case LUCID_O_RDWR: out = O_RDWR; break;
		default: out = O_RDONLY; break;
	}
	if ( f & LUCID_O_APPEND ) out |= O_APPEND;
	if ( f & LUCID_O_CREAT ) out |= O_CREAT;
	if ( f & LUCID_O_TRUNC ) out |= O_TRUNC;
	if ( f & LUCID_O_EXCL ) out |= O_EXCL;
#ifdef _WIN32
	out |= O_BINARY;
#endif
	return out;
}

bool FileServer::handle( const std::vector<uint8_t>& request, std::vector<uint8_t>& reply ) {
	Reader r( request );
	const uint32_t id = r.u32();
	const uint8_t command = r.u8();
	Writer w;
	w.u32( id );
	int32_t result = -1;
	Writer data;
	std::string path;

	switch ( command ) {
		case LUCID_DCLOAD_READ: {
			const int32_t handle = r.i32();
			const uint32_t size = r.u32();
			std::vector<uint8_t> buffer( size );
			if ( handle == 0 ) {
				// (the console's typed input: a read waits for some)
				const size_t n = hooks.input ? hooks.input( buffer.data(), size ) : 0;
				if ( n == 0 && size > 0 ) return false;
				result = (int32_t) n;
			} else if ( auto it = files.find( handle ); it != files.end() ) {
				result = (int32_t) ::read( it->second, buffer.data(), size );
			}
			if ( result > 0 ) data.raw( buffer.data(), (size_t) result );
		} break;
		case LUCID_DCLOAD_WRITE: {
			const int32_t handle = r.i32();
			if ( handle == 1 || handle == 2 ) {
				if ( hooks.output ) hooks.output( r.here(), r.left() );
				result = (int32_t) r.left();
			} else if ( auto it = files.find( handle ); it != files.end() ) {
				result = (int32_t) ::write( it->second, r.here(), (unsigned) r.left() );
			}
		} break;
		case LUCID_DCLOAD_OPEN: {
			const int32_t flags = r.i32(), mode = r.i32();
			if ( resolve( r.cstring(), path ) ) {
				const int fd = ::open( path.c_str(), hostFlags( flags ), mode ? mode : 0644 );
				if ( fd >= 0 ) { result = next++; files[result] = fd; }
			}
		} break;
		case LUCID_DCLOAD_CLOSE: {
			const int32_t handle = r.i32();
			if ( auto it = files.find( handle ); it != files.end() ) {
				result = ::close( it->second );
				files.erase( it );
			}
		} break;
		case LUCID_DCLOAD_CREAT: {
			const int32_t mode = r.i32();
			if ( resolve( r.cstring(), path ) ) {
				const int fd = ::open( path.c_str(), hostFlags( LUCID_O_WRONLY | LUCID_O_CREAT | LUCID_O_TRUNC ), mode ? mode : 0644 );
				if ( fd >= 0 ) { result = next++; files[result] = fd; }
			}
		} break;
		case LUCID_DCLOAD_LINK: {
			std::string to;
			const std::string from = r.cstring();
			if ( resolve( from, path ) && resolve( r.cstring(), to ) ) {
				std::error_code e;
				fs::create_hard_link( path, to, e );
				result = e ? -1 : 0;
			}
		} break;
		case LUCID_DCLOAD_UNLINK: {
			if ( resolve( r.cstring(), path ) ) {
				std::error_code e;
				result = fs::remove( path, e ) && !e ? 0 : -1;
			}
		} break;
		case LUCID_DCLOAD_CHDIR: {
			const std::string to = r.cstring();
			if ( resolve( to, path ) && fs::is_directory( path ) ) {
				// (kept as a console path)
				fs::path p = !to.empty() && to[0] == '/' ? fs::path( to ) : fs::path( cwd ) / to;
				cwd = p.lexically_normal().generic_string();
				result = 0;
			}
		} break;
		case LUCID_DCLOAD_CHMOD: {
			const int32_t mode = r.i32();
			if ( resolve( r.cstring(), path ) ) result = ::chmod( path.c_str(), mode );
		} break;
		case LUCID_DCLOAD_LSEEK: {
			const int32_t handle = r.i32(), offset = r.i32(), whence = r.i32();
			if ( auto it = files.find( handle ); it != files.end() ) result = (int32_t) ::lseek( it->second, offset, whence );
		} break;
		case LUCID_DCLOAD_FSTAT: {
			const int32_t handle = r.i32();
			struct stat s;
			if ( auto it = files.find( handle ); it != files.end() && ::fstat( it->second, &s ) == 0 ) { result = 0; putStat( data, s ); }
		} break;
		case LUCID_DCLOAD_TIME: result = (int32_t) std::time( nullptr ); break;
		case LUCID_DCLOAD_STAT: {
			struct stat s;
			if ( resolve( r.cstring(), path ) && ::stat( path.c_str(), &s ) == 0 ) { result = 0; putStat( data, s ); }
		} break;
		case LUCID_DCLOAD_UTIME: {
			const int32_t has = r.i32(), access = r.i32(), modified = r.i32();
			if ( resolve( r.cstring(), path ) ) {
				struct utimbuf times{ (time_t) access, (time_t) modified };
				result = ::utime( path.c_str(), has ? &times : nullptr );
			}
		} break;
		case LUCID_DCLOAD_OPENDIR: {
			result = 0; // (none: KallistiOS takes 0 for a failure here)
			std::error_code e;
			if ( resolve( r.cstring(), path ) && fs::is_directory( path, e ) ) {
				Directory d;
				d.names = { ".", ".." };
				for ( const auto& entry : fs::directory_iterator( path, e ) ) d.names.push_back( entry.path().filename().string() );
				if ( !e ) { result = next++; directories[result] = std::move( d ); }
			}
		} break;
		case LUCID_DCLOAD_CLOSEDIR: result = directories.erase( r.i32() ) ? 0 : -1; break;
		case LUCID_DCLOAD_READDIR: {
			result = 0;
			if ( auto it = directories.find( r.i32() ); it != directories.end() && it->second.at < it->second.names.size() ) {
				result = 1;
				data.text( it->second.names[it->second.at++] );
			}
		} break;
		case LUCID_DCLOAD_REWINDDIR: {
			if ( auto it = directories.find( r.i32() ); it != directories.end() ) { it->second.at = 0; result = 0; }
		} break;
		default: break; // (the console answers the rest itself)
	}
	if ( r.bad ) { result = -1; data.bytes.clear(); }
	w.i32( result );
	w.raw( data.bytes.data(), data.bytes.size() );
	reply = std::move( w.bytes );
	return true;
}

} // namespace lucid
