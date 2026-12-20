// the stub's screen: lines of the BIOS's font, drawn into whatever the display shows (its address, size, depth and interlace from its
// registers: the BIOS's at boot, a program's after it), the serial port drained between glyphs
#pragma once

#include <stdint.h>

// the display as it is now, cleared (and its border); `idle` is called often enough that the serial port's FIFO keeps up
void screen_begin( void ( *idle )( void ) );

// a line in place of the one at `row` (0 the top), in a grey (255 white): 0 drawn, -1 not now (the font's ROM was busy)
int screen_line( int row, const char* text, uint32_t grey );
