// packing on the console's side, for what it sends: LZ4's block format, greedily (fast, small, no allocation). Freestanding C, as the core
#pragma once

#include <stddef.h>
#include <stdint.h>

#ifdef __cplusplus
extern "C" {
#endif

// what `table` must hold: positions, by a hash of 4 bytes
#define LUCID_PACK_TABLE 4096

// `size` bytes (64 KB at most) packed into `out`: how many bytes that took, or 0 if not within `max` (or too big a block)
size_t lucid_pack_lz4( const uint8_t* in, size_t size, uint8_t* out, size_t max, uint16_t table[LUCID_PACK_TABLE] );

#ifdef __cplusplus
}
#endif
