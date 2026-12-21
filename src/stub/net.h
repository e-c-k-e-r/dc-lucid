// the stub's network (net.c): a Broadband Adapter, UDP to and from the PC, and an address from DHCP or the build
#pragma once

#include <stddef.h>
#include <stdint.h>

// the adapter found and started: 0, or -1 (none)
int net_start( uint32_t now );
// back from a program: the adapter as the stub left it, or started again if the program started it itself (KallistiOS's networking)
void net_resume( uint32_t now );
// what came: each UDP datagram to the console's port handed to `datagram`, ARP and DHCP answered; and DHCP's timers
void net_poll( uint32_t now, void ( *datagram )( const uint8_t* data, size_t size ) );
// a datagram to the PC: the one adopted, or broadcast while there is none (at most once a second: the link's HELLOs)
void net_send( const uint8_t* data, size_t size, uint32_t now );
// the PC is where the datagram being handed on came from
void net_adopt( void );
// the console's address (0: none yet)
uint32_t net_address( void );
