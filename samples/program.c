// a program that is lucid's own: its console's lines echoed, a file read through lucid's transport, bands on the screen for a shot, the
// PC's request to stop (to run another) handled in its loop, and `gdb`: KallistiOS's GDB stub over lucid's link while the loop goes on
#include <lucid/lucid.h>

#include <arch/gdb.h>

#include <dc/video.h>
#include <kos/thread.h>
#include <stdio.h>
#include <string.h>

static volatile int asked = 0, frames = 0;
static void onExit( void ) { asked = 1; }
// (a place for a breakpoint, once a loop)
void frame( void ) { ++frames; }

int main( int argc, char** argv ) {
	lucid_init( "lucid-program" );
	lucid_on_exit( onExit );
	printf( "program: up\n" );
	for ( int y = 0; y < 480; ++y )
		for ( int x = 0; x < 640; ++x ) vram_s[y * 640 + x] = (uint16_t) ( ( x < 320 ? 0xF800 : 0x001F ) | ( ( y / 60 ) & 1 ? 0x07E0 : 0 ) );
	char text[64] = { 0 };
	FILE* f = fopen( "/pc/hello.txt", "r" );
	if ( f ) { fread( text, 1, sizeof( text ) - 1, f ); fclose( f ); }
	printf( "program: read %s", text );
	char line[128];
	while ( !asked ) {
		lucid_poll();
		frame();
		if ( lucid_console_read( line, sizeof( line ) ) ) {
			char out[160];
			const int n = snprintf( out, sizeof( out ), "echo: %s\n", line );
			lucid_console_write( out, (size_t) n );
			if ( strcmp( line, "quit" ) == 0 ) break;
			if ( strcmp( line, "gdb" ) == 0 ) gdb_init(); // (it stops here until GDB attaches)
		}
		thd_sleep( 10 );
	}
	printf( "program: stopping (%s)\n", asked ? "asked" : "quit" );
	return asked ? 5 : 3;
}
