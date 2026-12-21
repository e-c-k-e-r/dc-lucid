// a KallistiOS program that knows nothing of lucid and does not end: it reads a line typed on the PC (stdin, through dcload), then prints
// every second. A push while it runs has the stub reboot the console
#include <stdio.h>
#include <string.h>
#include <unistd.h>

int main( int argc, char** argv ) {
	printf( "loop: type a line\n" );
	fflush( stdout );
	char line[128] = { 0 };
	if ( fgets( line, sizeof( line ), stdin ) ) line[strcspn( line, "\r\n" )] = 0;
	printf( "loop: got \"%s\"\n", line );
	for ( int i = 0;; ++i ) {
		printf( "loop: %d\n", i );
		sleep( 1 );
	}
	return 0;
}
