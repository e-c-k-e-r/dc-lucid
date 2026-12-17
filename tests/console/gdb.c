// KallistiOS's GDB stub over dcload (the stub's packet syscall): it stops at gdb_init until GDB attaches through `lucid serve`'s port
#include <arch/gdb.h>
#include <stdio.h>

static volatile int total = 0;

void step( int i ) { total += i * i; }

int main( int argc, char** argv ) {
	printf( "gdb: waiting for GDB\n" );
	gdb_init();
	for ( int i = 0; i < 5; ++i ) step( i );
	printf( "gdb: total %d\n", total );
	return total;
}
