// a packed run of bytes unpacked into its place as its packed bytes come, in whatever pieces, a bounded amount at a time (its caller can
// see to other things between: the serial port's FIFO). Freestanding C, as the core: the stub has it, and anything else on the console may
#pragma once

#include <lucid/messages.h>

#include <stddef.h>
#include <stdint.h>

#ifdef __cplusplus
extern "C" {
#endif

typedef struct lucid_unpack {
	uint8_t* out;
	uint32_t size, at; // (what is to be written, and what has been)
	uint32_t literals, match, offset;
	uint8_t method, state, token, bad;
} lucid_unpack;

// what is unpacked here: 1 << method each
#define LUCID_UNPACKS ( 1u << LUCID_PACK_LZ4 )

// a run of `size` bytes, packed with `method`, to be written at `out` (an unknown method: bad)
void lucid_unpack_begin( lucid_unpack* u, uint8_t method, uint8_t* out, uint32_t size );

// packed bytes, the next in order: how many were taken (fewer than `size` once `budget` bytes were written; what was written is
// out[at before .. at after]). Never writes or reads outside `out`'s run: bytes that would are bad, and so is anything after the run's end
size_t lucid_unpack_input( lucid_unpack* u, const uint8_t* in, size_t size, uint32_t budget );

// a match taken but not all written: more calls (with or without bytes) write it
int lucid_unpack_owed( const lucid_unpack* u );

// the run unpacked, all of it
int lucid_unpack_done( const lucid_unpack* u );

#ifdef __cplusplus
}
#endif
