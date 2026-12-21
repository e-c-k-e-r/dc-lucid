// the console's network (net.c): a Broadband Adapter, UDP to and from the PC, and an address from DHCP or the build. Its state is one
// struct, the stub's: a program's lucid takes it over while the program runs (the stub's header points to it), so the adapter goes on as
// it was, with no reset: the same ring, the same address, the same PC
#pragma once

#include <stddef.h>
#include <stdint.h>

#define LUCID_NET_MAGIC 0x4C4E3031u // ("LN01": this layout)

typedef struct lucid_net {
	uint32_t magic;
	uint32_t clock;         // (the last time its owner gave: the times here are in that owner's clock, moved to the next owner's)
	uint32_t address, mask; // (the console's: 0 none yet)
	uint8_t mac[6], curTx, pcKnown;
	uint16_t curRx;
	struct { uint8_t mac[6]; uint16_t port; uint32_t ip; } pc;
	uint32_t broadcastAt;
	struct { uint32_t xid, server, offered, retryAt, renewAt, startedAt; uint8_t state; } dhcp;
} lucid_net;

// the adapter found and started, its state in `net` (kept if it is there already: the address, the lease, the PC): 0, or -1 (none)
int net_start( lucid_net* net, uint32_t now );
// `net` taken over at `now`, from whoever had it (a program's lucid at its start, the stub after a program): 0, or -1 (not a lucid_net,
// or the adapter is not as it was left: another driver has it, as KallistiOS's networking does once a program starts it)
int net_attach( lucid_net* net, uint32_t now );
// what came: each UDP datagram to the console's port handed to `datagram`, ARP and DHCP answered; and DHCP's timers
void net_poll( uint32_t now, void ( *datagram )( const uint8_t* data, size_t size ) );
// a datagram to the PC: the one adopted, or broadcast while there is none (at most once a second: the link's HELLOs)
void net_send( const uint8_t* data, size_t size, uint32_t now );
// the PC is where the datagram being handed on came from
void net_adopt( void );
// the console's address (0: none yet)
uint32_t net_address( void );
// whether this driver still has the adapter (a program's own networking may have taken it)
int net_alive( void );

// another driver carrying lucid's frames, the adapter its (a program's own networking: net_kos.c): what transmits a frame of two parts,
// and the console's address as it has it; NULL, NULL: none again. 0, or -1 (no state to carry on: the PC isn't known)
int net_carrier( void ( *send )( const uint8_t* a, size_t an, const uint8_t* b, size_t bn ), uint32_t ( *address )( void ) );
// a frame the other driver received: lucid's (UDP to the console's port: its payload handed to `bytes`, its sender kept for net_adopt), 1;
// or not, 0
int net_frame( const uint8_t* frame, size_t size, void ( *bytes )( const uint8_t* data, size_t size ) );

// (net_kos.c, in a program's lucid when the program asks for it, LUCID_KOS_NET in lucid.h) lucid's frames on KallistiOS's networking:
// sent through its driver, and those to the console's port taken from what it receives (handed to `bytes` from its receiving thread, or
// from net_kos_poll), the rest left to its stack. 0, or -1 (KallistiOS's networking isn't up, or no PC is known)
int net_kos_start( void ( *bytes )( const uint8_t* data, size_t size ) );
void net_kos_stop( void );
// (interrupts off: its driver polled, as KallistiOS's dcload-ip does)
void net_kos_poll( void );
