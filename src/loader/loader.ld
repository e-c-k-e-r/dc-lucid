/* the loader: the disc's 1ST_READ.BIN, at 0x8c010000 */
OUTPUT_FORMAT( "elf32-shl" )
OUTPUT_ARCH( sh )
ENTRY( _start )
MEMORY { loader ( rwx ) : ORIGIN = 0x8c010000, LENGTH = 0x100000 }
SECTIONS {
	.text : { KEEP( *(.text.start) ) *(.text*) *(.rodata*) *(.data*) } > loader
	/DISCARD/ : { *(.comment) *(.eh_frame*) *(.note*) }
}
