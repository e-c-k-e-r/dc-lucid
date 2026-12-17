/* the stub: 0x8c004000 up to 0x8c00f000, its stack the 4 KB below 0x8c010000, where programs begin */
OUTPUT_FORMAT( "elf32-shl" )
OUTPUT_ARCH( sh )
ENTRY( _start )
MEMORY { stub ( rwx ) : ORIGIN = 0x8c004000, LENGTH = 0xB000 }
SECTIONS {
	.text : { KEEP( *(.text.start) ) *(.text*) } > stub
	.rodata : { *(.rodata*) } > stub
	.data : { *(.data*) } > stub
	.bss ( NOLOAD ) : { _bss_start = .; *(.bss*) *(COMMON) . = ALIGN( 4 ); _bss_end = .; } > stub
	/DISCARD/ : { *(.comment) *(.eh_frame*) *(.note*) }
}
