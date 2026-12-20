// the stub's screen (screen.h)
#include "screen.h"

#include <stddef.h>

// the BIOS's font syscall (start.S): 0 the font's address, 1 its ROM locked (0: it was), 2 unlocked
extern uint32_t lucid_font( int function );

#define FB_R_CTRL ( *(volatile uint32_t*) 0xA05F8044 )
#define FB_R_SOF1 ( *(volatile uint32_t*) 0xA05F8050 )
#define FB_R_SOF2 ( *(volatile uint32_t*) 0xA05F8054 )
#define FB_R_SIZE ( *(volatile uint32_t*) 0xA05F805C )
#define SPG_CONTROL ( *(volatile uint32_t*) 0xA05F80D0 )
#define VO_BORDER_COL ( *(volatile uint32_t*) 0xA05F8040 )
#define VRAM 0xA5000000u // (the 32-bit area, where the display's addresses are)
#define VRAM_SIZE 0x800000u

// the font's narrow glyphs: 12 x 24, rows of 12 bits packed two to 3 bytes, the first pixel the highest bit; '!' to '~' its 1st to 94th
#define GLYPH_WIDTH 12
#define GLYPH_HEIGHT 24
#define GLYPH_BYTES 36

#define ROWS 8
#define COLUMNS 48
#define LEFT 48
#define TOP 48
#define LEADING 36

static struct {
	int ok;
	uint32_t sof[2], interlaced, depth, bytes, pitch, lineBytes, width, height;
	const uint8_t* font;
	void ( *idle )( void );
	char shown[ROWS][COLUMNS];
} screen;

// a frame's pixel: its line from its field when interlaced
static inline volatile uint8_t* pixel( uint32_t x, uint32_t y ) {
	const uint32_t field = screen.interlaced ? y & 1 : 0, line = screen.interlaced ? y >> 1 : y;
	return (volatile uint8_t*) ( VRAM + screen.sof[field] + line * screen.pitch + x * screen.bytes );
}

static uint32_t colour( uint32_t grey ) {
	switch ( screen.depth ) {
		case 0: return ( grey >> 3 ) * 0x0421u;                                          // (RGB555)
		case 1: return ( ( grey >> 3 ) << 11 ) | ( ( grey >> 2 ) << 5 ) | ( grey >> 3 ); // (RGB565)
		default: return grey * 0x010101u;                                                // (RGB888, packed or in 32 bits)
	}
}

static inline void put( volatile uint8_t* p, uint32_t c ) {
	if ( screen.bytes == 2 ) *(volatile uint16_t*) p = (uint16_t) c;
	else if ( screen.bytes == 4 ) *(volatile uint32_t*) p = c;
	else { p[0] = (uint8_t) c; p[1] = (uint8_t) ( c >> 8 ); p[2] = (uint8_t) ( c >> 16 ); }
}

void screen_begin( void ( *idle )( void ) ) {
	screen.idle = idle;
	screen.ok = 0;
	if ( !screen.font ) screen.font = (const uint8_t*) lucid_font( 0 );
	const uint32_t size = FB_R_SIZE, words = ( size & 0x3FF ) + 1, modulus = ( size >> 20 ) & 0x3FF, lines = ( ( size >> 10 ) & 0x3FF ) + 1;
	screen.depth = ( FB_R_CTRL >> 2 ) & 3;
	screen.bytes = screen.depth == 2 ? 3 : screen.depth == 3 ? 4 : 2;
	screen.interlaced = ( SPG_CONTROL >> 4 ) & 1;
	screen.sof[0] = FB_R_SOF1 & 0x7FFFFC;
	screen.sof[1] = screen.interlaced ? FB_R_SOF2 & 0x7FFFFC : screen.sof[0];
	screen.lineBytes = words * 4;
	screen.pitch = ( words + ( modulus ? modulus - 1 : 0 ) ) * 4;
	screen.width = screen.lineBytes / screen.bytes;
	screen.height = lines * ( screen.interlaced ? 2 : 1 );
	// (registers that say something outside video memory: not drawn)
	for ( int f = 0; f < 2; ++f ) if ( screen.sof[f] + lines * screen.pitch > VRAM_SIZE ) return;
	VO_BORDER_COL = 0;
	for ( uint32_t y = 0; y < screen.height; ++y ) {
		volatile uint32_t* p = (volatile uint32_t*) pixel( 0, y );
		for ( uint32_t i = 0; i < screen.lineBytes / 4; ++i ) p[i] = 0;
		screen.idle();
	}
	for ( int r = 0; r < ROWS; ++r ) for ( int c = 0; c < COLUMNS; ++c ) screen.shown[r][c] = ' ';
	screen.ok = 1;
}

int screen_line( int row, const char* text, uint32_t grey ) {
	if ( !screen.ok || row < 0 || row >= ROWS || (uint32_t) ( TOP + row * LEADING + GLYPH_HEIGHT ) > screen.height ) return 0;
	const uint32_t top = TOP + row * LEADING, fg = colour( grey );
	int locked = 0;
	// (only what differs from what is there: a glyph cell at a time, background and all)
	for ( int i = 0; i < COLUMNS; ++i ) {
		const char c = *text ? *text++ : ' ';
		const uint32_t left = LEFT + i * GLYPH_WIDTH;
		if ( left + GLYPH_WIDTH > screen.width ) break;
		if ( c == screen.shown[row][i] ) continue;
		const int blank = c <= ' ' || c > '~';
		if ( !blank && !locked ) {
			if ( lucid_font( 1 ) != 0 ) return -1;
			locked = 1;
		}
		const uint8_t* g = screen.font + ( blank ? 0 : ( c - ' ' ) * GLYPH_BYTES );
		for ( uint32_t y = 0; y < GLYPH_HEIGHT; y += 2, g += 3 ) {
			const uint32_t bits[2] = { blank ? 0 : (uint32_t) g[0] << 4 | g[1] >> 4, blank ? 0 : (uint32_t) ( g[1] & 0xF ) << 8 | g[2] };
			for ( int k = 0; k < 2; ++k ) {
				volatile uint8_t* p = pixel( left, top + y + (uint32_t) k );
				for ( uint32_t x = 0; x < GLYPH_WIDTH; ++x, p += screen.bytes ) put( p, ( bits[k] & ( 0x800u >> x ) ) ? fg : 0 );
			}
		}
		screen.shown[row][i] = c;
		screen.idle();
	}
	if ( locked ) lucid_font( 2 );
	return 0;
}
