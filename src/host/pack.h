// packing runs of bytes for the console to unpack as they come (lucid/unpack.h), with what this build has
#pragma once

#include <cstddef>
#include <cstdint>
#include <vector>

namespace lucid {

// what can be packed here: 1 << method each (LUCID_PACK_)
uint32_t packMethods();

// a run packed with `method`; empty if it cannot be, or would not be smaller
std::vector<uint8_t> pack( uint8_t method, const uint8_t* data, size_t size );

} // namespace lucid
