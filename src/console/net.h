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
