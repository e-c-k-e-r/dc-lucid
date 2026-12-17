// a KallistiOS program that knows nothing of lucid: it finds dcload (the stub) and uses it as it would dcload-serial. Its output, /pc's
// files and directories, and its exit code show what came through
#include <dirent.h>
#include <stdio.h>
#include <string.h>
#include <sys/stat.h>

int main( int argc, char** argv ) {
	printf( "hello: running\n" );
	char text[64] = { 0 };
	FILE* f = fopen( "/pc/hello.txt", "r" );
	if ( f ) { fread( text, 1, sizeof( text ) - 1, f ); fclose( f ); }
	printf( "hello: read \"%s\"\n", text );
	DIR* d = opendir( "/pc" );
	if ( d ) {
		struct dirent* e;
		while ( ( e = readdir( d ) ) ) printf( "hello: entry %s\n", e->d_name );
		closedir( d );
	}
	FILE* o = fopen( "/pc/out.txt", "w" );
	if ( o ) { fprintf( o, "written by the console\n" ); fclose( o ); }
	struct stat s;
	if ( stat( "/pc/hello.txt", &s ) == 0 ) printf( "hello: size %d\n", (int) s.st_size );
	printf( "hello: done\n" );
	return 7;
}
