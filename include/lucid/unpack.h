// a packed run of bytes unpacked into its place as its packed bytes come, in whatever pieces, a bounded amount at a time (its caller can
// see to other things between: the serial port's FIFO). Freestanding C, as the core: the stub has it, and anything else on the console may
#pragma once

#include <lucid/messages.h>

#include <stddef.h>
#include <stdint.h>

#ifdef __cplusplus
extern "C" {
#endif

// LZMA's literal context and position bits (lc + lp) unpacked at most: its probabilities are 1846 + 768 << this, 2 bytes each (1: 6.8 KB)
#ifndef LUCID_UNPACK_LZMA_LCLP
#define LUCID_UNPACK_LZMA_LCLP 1
#endif

typedef struct lucid_unpack {
	uint8_t* out;
	uint32_t size, at;      // (what is to be written, and what has been)
	uint32_t packed, taken; // (the packed bytes there are, and those taken)
	uint8_t method, state, bad;
	union {
		struct {
			uint32_t literals, match, offset;
			uint8_t token;
		} lz4;
		struct lucid_unpack_lzma {
			uint32_t range, code, rep[4], match; // (match: bytes of one still to write)
			uint8_t lc, lp, pb, state, have, pos, under;
			uint8_t in[64]; // (what has come, ahead of what is decoded: a symbol takes 26 bytes at most)
			uint16_t probs[1846 + ( 0x300 << LUCID_UNPACK_LZMA_LCLP )];
		} lzma;
	} m;
} lucid_unpack;

// what is unpacked here: 1 << method each
#define LUCID_UNPACKS ( ( 1u << LUCID_PACK_LZ4 ) | ( 1u << LUCID_PACK_LZMA ) )

// a run of `size` bytes, packed with `method` into `packed` bytes, to be written at `out` (an unknown method: bad)
void lucid_unpack_begin( lucid_unpack* u, uint8_t method, uint8_t* out, uint32_t size, uint32_t packed );

// packed bytes, the next in order: how many were taken (fewer than `size` once `budget` was spent: a byte written 1, an LZMA symbol
// decoded 8; what was written is out[at before .. at after]). Never writes or reads outside `out`'s run: bytes that would are bad, and so
// is anything past `packed`
size_t lucid_unpack_input( lucid_unpack* u, const uint8_t* in, size_t size, uint32_t budget );

// bytes to write with no more packed ones: more calls (with or without bytes) write them
int lucid_unpack_owed( const lucid_unpack* u );

// the run unpacked, all of it
int lucid_unpack_done( const lucid_unpack* u );

#ifdef __cplusplus
}
#endif
