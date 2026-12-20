// the SH-4's serial port with a FIFO (SCIF): its registers and what the console's tiers do with them. Polled here; a program's library adds
// its receive interrupt
#pragma once

#include <stdint.h>

#define SCIF_SMR ( *(volatile uint16_t*) 0xFFE80000 )
#define SCIF_BRR ( *(volatile uint8_t*) 0xFFE80004 )
#define SCIF_SCR ( *(volatile uint16_t*) 0xFFE80008 )
#define SCIF_FTDR ( *(volatile uint8_t*) 0xFFE8000C )
#define SCIF_FSR ( *(volatile uint16_t*) 0xFFE80010 )
#define SCIF_FRDR ( *(volatile uint8_t*) 0xFFE80014 )
#define SCIF_FCR ( *(volatile uint16_t*) 0xFFE80018 )
#define SCIF_FDR ( *(volatile uint16_t*) 0xFFE8001C )
#define SCIF_SPTR ( *(volatile uint16_t*) 0xFFE80020 )
#define SCIF_LSR ( *(volatile uint16_t*) 0xFFE80024 )

// FSR's bits: receive error, transmit end, transmit FIFO has room, break, framing / parity errors, receive FIFO full enough, data ready
#define SCIF_FSR_ER 0x80
#define SCIF_FSR_TEND 0x40
#define SCIF_FSR_TDFE 0x20
#define SCIF_FSR_BRK 0x10
#define SCIF_FSR_RDF 0x02
#define SCIF_FSR_DR 0x01

// the peripheral clock the baud is divided from
#define SCIF_CLOCK 50000000u

// the baud divider (BRR, N) for the nearest baud: 50 MHz / (32 (N + 1)); 781,250 and 1,562,500 exactly
static inline uint8_t scif_divider( uint32_t baud ) {
	uint32_t n = ( SCIF_CLOCK + 16u * baud ) / ( 32u * baud );
	if ( n < 1 ) n = 1;
	if ( n > 256 ) n = 256;
	return (uint8_t) ( n - 1 );
}

// what the baud divider gives
static inline uint32_t scif_baud_of( uint32_t baud ) { return SCIF_CLOCK / ( 32u * ( scif_divider( baud ) + 1u ) ); }

// 8N1 at a divider, both FIFOs empty, no interrupts, no flow control
static inline void scif_start( uint8_t divider ) {
	SCIF_SCR = 0;
	SCIF_FCR = 0x06; // (both FIFOs reset)
	SCIF_SMR = 0;    // (8 bits, no parity, 1 stop, the clock undivided)
	SCIF_BRR = divider;
	// (a bit's time before it is used: well over one at any baud)
	for ( volatile int i = 0; i < 20000; ++i ) {}
	SCIF_FCR = 0x00; // (receive trigger at 1 byte, transmit at 8, no modem control)
	SCIF_SPTR = 0;
	(void) SCIF_FSR;
	SCIF_FSR = 0;
	(void) SCIF_LSR;
	SCIF_LSR = 0;
	SCIF_SCR = 0x30; // (transmit and receive on)
}

static inline void scif_init( uint32_t baud ) { scif_start( scif_divider( baud ) ); }

// bytes lost: the receive FIFO full when they came
static uint32_t scif_overruns = 0;

// a byte received, or -1; errors and overruns are cleared (what they cost is a frame the link sends again)
static inline int scif_read_byte( void ) {
	const uint16_t status = SCIF_FSR;
	if ( status & ( SCIF_FSR_ER | SCIF_FSR_BRK ) ) SCIF_FSR = (uint16_t) ( status & ~( SCIF_FSR_ER | SCIF_FSR_BRK ) );
	if ( SCIF_LSR & 1 ) { SCIF_LSR = 0; ++scif_overruns; }
	if ( ( SCIF_FDR & 0x1F ) == 0 ) return -1;
	const int c = SCIF_FRDR;
	SCIF_FSR = (uint16_t) ( SCIF_FSR & ~( SCIF_FSR_RDF | SCIF_FSR_DR ) );
	return c;
}

static inline void scif_write_byte( uint8_t c ) {
	while ( ( ( SCIF_FDR >> 8 ) & 0x1F ) >= 16 ) {}
	SCIF_FTDR = c;
	SCIF_FSR = (uint16_t) ( SCIF_FSR & ~( SCIF_FSR_TDFE | SCIF_FSR_TEND ) );
}

static inline void scif_write( const uint8_t* data, uint32_t size ) {
	while ( size-- ) scif_write_byte( *data++ );
}

// everything written has left
static inline void scif_drain( void ) {
	while ( !( SCIF_FSR & SCIF_FSR_TEND ) ) {}
}
