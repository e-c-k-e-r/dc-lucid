// a program for the console: an ELF's loadable segments as records (bytes at an address, and zeros past them: .bss), and how it is uploaded
#pragma once

#include <cstdint>
#include <string>
#include <vector>

namespace lucid {

// a function of a program's: where it is, how long, its name
struct Symbol {
	uint32_t address = 0, size = 0;
	std::string name;
};

struct Program {
	struct Record {
		uint32_t address = 0;
		std::vector<uint8_t> bytes;
		uint32_t zeros = 0; // (after the bytes)
	};
	uint32_t entry = 0;
	std::vector<Record> records;
	size_t bytes = 0;
	uint32_t crc = 0; // (of every record's bytes, in order)
	std::vector<Symbol> functions; // (its symbol table's, by address: none if it was stripped)
};

// an address as the function it is in and how far in ("main+0x1c"); empty if no function has it
std::string nameOf( const std::vector<Symbol>& functions, uint32_t address );

// an SH-4 little-endian ELF32's PT_LOAD segments; addresses must be in the console's RAM past its loader's 64 KB (0x8c010000-0x8d000000,
// or the same through another area)
bool readElf( const std::vector<uint8_t>& file, Program& program, std::string& error );

// the upload's messages (each one frame of up to `payload` bytes, the last END), named, run when done if asked; each record packed with
// whichever of `methods` (1 << LUCID_PACK_ each) makes it smallest, if any makes it smaller
std::vector<std::vector<uint8_t>> uploadMessages( const Program& program, size_t payload, const std::string& name, bool run, uint32_t methods = 0 );

// a PNG of RGB rows
std::vector<uint8_t> encodePng( const uint8_t* rgb, uint32_t width, uint32_t height );

} // namespace lucid
