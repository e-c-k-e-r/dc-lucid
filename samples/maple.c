// a program that shows what is on the controller ports and what comes from it: each unit's name and what it says it can do, a controller's
// buttons, sticks and triggers, a keyboard's keys, a mouse's moves and buttons; on the screen as they are, in the log as they change. The
// ports are looked at again each frame, so a unit that answers late or comes and goes shows. And the bus itself: KallistiOS's count of
// vblanks (each starts its transfers) and of transfers done, and the ports it has scanned (on the screen, and in the log every 5 s). The
// PC's stop ends it
#include <lucid/lucid.h>

#include <dc/biosfont.h>
#include <dc/maple.h>
#include <dc/maple/controller.h>
#include <dc/maple/keyboard.h>
#include <dc/maple/mouse.h>
#include <dc/video.h>
#include <kos/thread.h>
#include <stdarg.h>
#include <stdio.h>
#include <string.h>

#define PORTS 4
#define UNITS 6
#define ROWS 19
#define COLUMNS 52

static volatile int asked = 0;
static void onExit( void ) { asked = 1; }

// what was said of each unit: its name (empty: nothing there), its buttons, a mouse's place, what was typed on it
static struct {
	char name[128];
	uint32_t buttons;
	int x, y, z;
	char typed[COLUMNS - 8];
} units[PORTS][UNITS];

static const struct { uint32_t function; const char* name; } functions[] = {
	{ MAPLE_FUNC_CONTROLLER, "controller" }, { MAPLE_FUNC_KEYBOARD, "keyboard" }, { MAPLE_FUNC_MOUSE, "mouse" }, { MAPLE_FUNC_MEMCARD, "memory" },
	{ MAPLE_FUNC_LCD, "screen" }, { MAPLE_FUNC_CLOCK, "clock" }, { MAPLE_FUNC_PURUPURU, "rumble" }, { MAPLE_FUNC_MICROPHONE, "microphone" },
	{ MAPLE_FUNC_CAMERA, "camera" }, { MAPLE_FUNC_LIGHTGUN, "lightgun" }, { MAPLE_FUNC_ARGUN, "AR gun" },
};

typedef struct { uint32_t bit; const char* name; } button_t;
static const button_t padButtons[] = {
	{ CONT_A, "A" }, { CONT_B, "B" }, { CONT_C, "C" }, { CONT_D, "D" }, { CONT_X, "X" }, { CONT_Y, "Y" }, { CONT_Z, "Z" },
	{ CONT_START, "START" }, { CONT_DPAD_UP, "UP" }, { CONT_DPAD_DOWN, "DOWN" }, { CONT_DPAD_LEFT, "LEFT" }, { CONT_DPAD_RIGHT, "RIGHT" },
	{ CONT_DPAD2_UP, "UP2" }, { CONT_DPAD2_DOWN, "DOWN2" }, { CONT_DPAD2_LEFT, "LEFT2" }, { CONT_DPAD2_RIGHT, "RIGHT2" }, { 0, NULL },
};
static const button_t mouseButtons[] = {
	{ MOUSE_LEFTBUTTON, "LEFT" }, { MOUSE_RIGHTBUTTON, "RIGHT" }, { MOUSE_MIDDLEBUTTON, "MIDDLE" }, { MOUSE_SIDEBUTTON, "SIDE" }, { 0, NULL },
};
static const char* regions[] = { "?", "JP", "US", "UK", "DE", "FR", "IT", "ES" };

// text put together in a line
typedef struct { char text[128]; size_t n; } line_t;
static void put( line_t* l, const char* format, ... ) {
	va_list a;
	va_start( a, format );
	const int k = vsnprintf( l->text + l->n, sizeof( l->text ) - l->n, format, a );
	va_end( a );
	if ( k > 0 ) l->n = l->n + (size_t) k < sizeof( l->text ) ? l->n + (size_t) k : sizeof( l->text ) - 1;
}

// the buttons held, or (`changes`) those pressed and released since `was` (+A -B)
static void putButtons( line_t* l, const button_t* names, uint32_t now, uint32_t was, int changes ) {
	for ( const button_t* b = names; b->name; ++b ) {
		if ( !changes && ( now & b->bit ) ) put( l, " %s", b->name );
		if ( changes && ( ( now ^ was ) & b->bit ) ) put( l, " %c%s", ( now & b->bit ) ? '+' : '-', b->name );
	}
}

// the screen: lines drawn only where they changed
static char shown[ROWS][COLUMNS + 1];
static void row( int r, const char* text ) {
	if ( r < 0 || r >= ROWS ) return;
	char padded[COLUMNS + 1];
	snprintf( padded, sizeof( padded ), "%-*.*s", COLUMNS, COLUMNS, text );
	if ( strcmp( padded, shown[r] ) == 0 ) return;
	strcpy( shown[r], padded );
	bfont_draw_str( vram_s + ( 12 + r * 24 ) * 640 + 8, 640, true, padded );
}

// a unit's name and what it can do
static void describe( maple_device_t* dev, char* out, size_t size ) {
	char name[31];
	memcpy( name, dev->info.product_name, 30 );
	name[30] = 0;
	for ( int i = 29; i >= 0 && name[i] == ' '; --i ) name[i] = 0;
	line_t l = { .n = 0 };
	put( &l, "%s:", name );
	for ( size_t i = 0; i < sizeof( functions ) / sizeof( functions[0] ); ++i )
		if ( dev->info.functions & functions[i].function ) put( &l, " %s", functions[i].name );
	snprintf( out, size, "%s", l.text );
}

// one unit: what it says it is, and what comes from it (said in the log when it changes); the rows it took
static int unit( int p, int u, int r ) {
	maple_device_t* dev = maple_enum_dev( p, u );
	char name[128] = "";
	if ( dev && dev->valid ) describe( dev, name, sizeof( name ) );
	if ( strcmp( name, units[p][u].name ) != 0 ) {
		printf( "%c%d: %s\n", 'A' + p, u, *name ? name : "gone" );
		memset( &units[p][u], 0, sizeof( units[p][u] ) );
		strcpy( units[p][u].name, name );
	}
	if ( !*name ) return 0;
	line_t l = { .n = 0 }, changed = { .n = 0 };
	put( &l, "%c%d %s", 'A' + p, u, name );
	row( r, l.text );
	l.n = 0;
	l.text[0] = 0;
	const uint32_t f = dev->drv ? dev->drv->functions : 0;
	if ( f & MAPLE_FUNC_CONTROLLER ) {
		const cont_state_t* s = (const cont_state_t*) maple_dev_status( dev );
		if ( !s ) return 1;
		putButtons( &changed, padButtons, s->buttons, units[p][u].buttons, 1 );
		units[p][u].buttons = s->buttons;
		put( &l, "  stick %+4d%+5d  2nd %+4d%+5d  L%4d R%4d ", s->joyx, s->joyy, s->joy2x, s->joy2y, s->ltrig, s->rtrig );
		putButtons( &l, padButtons, s->buttons, 0, 0 );
	} else if ( f & MAPLE_FUNC_KEYBOARD ) {
		const kbd_state_t* s = kbd_get_state( dev );
		char* typed = units[p][u].typed;
		int k;
		while ( ( k = kbd_queue_pop( dev, true ) ) != KBD_QUEUE_END ) {
			size_t n = strlen( typed );
			if ( k >= 0x20 && k < 0x7F ) {
				put( &changed, " '%c'", k );
				if ( n + 1 >= sizeof( units[p][u].typed ) ) { memmove( typed, typed + 1, n ); --n; }
				typed[n] = (char) k;
				typed[n + 1] = 0;
			} else if ( k == '\b' ) {
				put( &changed, " backspace" );
				if ( n ) typed[n - 1] = 0;
			} else if ( k == '\n' || k == '\r' ) {
				put( &changed, " enter" );
				typed[0] = 0;
			} else put( &changed, " key 0x%02x (shift etc. 0x%02x)", k & 0xFF, ( k >> 8 ) & 0xFF );
		}
		put( &l, "  %s, typed: %s_", s && s->region < 8 ? regions[s->region] : "?", typed );
	} else if ( f & MAPLE_FUNC_MOUSE ) {
		const mouse_state_t* s = (const mouse_state_t*) maple_dev_status( dev );
		if ( !s ) return 1;
		putButtons( &changed, mouseButtons, s->buttons, units[p][u].buttons, 1 );
		units[p][u].buttons = s->buttons;
		units[p][u].x += s->dx;
		units[p][u].y += s->dy;
		units[p][u].z += s->dz;
		put( &l, "  at %+5d %+5d  wheel %+4d ", units[p][u].x, units[p][u].y, units[p][u].z );
		putButtons( &l, mouseButtons, s->buttons, 0, 0 );
	} else return 1;
	if ( changed.n ) printf( "%c%d:%s\n", 'A' + p, u, changed.text );
	row( r + 1, l.text );
	return 2;
}

int main( int argc, char** argv ) {
	lucid_init( "lucid-maple" );
	lucid_on_exit( onExit );
	vid_clear( 0, 0, 0 );
	row( 0, "lucid-maple: the controller ports" );
	for ( int frame = 0; !asked; ++frame ) {
		lucid_poll();
		int r = 2;
		for ( int p = 0; p < PORTS; ++p )
			for ( int u = 0; u < UNITS; ++u ) r += unit( p, u, r );
		if ( r == 2 ) row( r++, "nothing attached" );
		while ( r < ROWS - 1 ) row( r++, "" );
		if ( frame % 60 == 0 ) {
			char bus[COLUMNS + 1];
			snprintf( bus, sizeof( bus ), "bus: %d vblanks, %d transfers, scanned %x", maple_state.vbl_cntr, maple_state.dma_cntr,
			          maple_state.scan_ready_mask );
			row( ROWS - 1, bus );
			if ( frame % 300 == 0 ) printf( "maple: %s\n", bus );
		}
		thd_sleep( 16 );
	}
	printf( "maple: stopping\n" );
	return 0;
}
