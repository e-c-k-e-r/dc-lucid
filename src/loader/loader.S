! lucid's loader: the disc's program, which the BIOS runs at 0x8c010000. It puts the stub it carries at 0x8c004000 and starts it there
	.section .text.start, "ax"
	.global _start
_start:
	mov.l	sr_value, r0
	ldc	r0, sr
	! (what the BIOS left in the cache, written back before the stub's place is written)
	mov.l	purge_p2, r0
	jsr	@r0
	nop
	! the stub, through P2 (uncached)
	mov.l	stub_begin, r1
	mov.l	stub_end, r2
	mov.l	stub_place, r3
1:	cmp/hs	r2, r1
	bt	2f
	mov.l	@r1+, r0
	mov.l	r0, @r3
	bra	1b
	add	#4, r3
2:	mov.l	purge_p2, r0
	jsr	@r0
	nop
	mov.l	stub_entry, r0
	jmp	@r0
	nop

! every operand cache line written back and invalidated, and the instruction cache invalidated (run at its P2 address)
	.align	2
purge:
	mov.l	oc_array, r1
	mov.l	oc_lines, r2
	mov	#0, r0
3:	mov.l	r0, @r1
	add	#32, r1
	dt	r2
	bf	3b
	mov.l	ccr, r1
	mov.l	@r1, r0
	mov.l	ccr_ici, r2
	or	r2, r0
	mov.l	r0, @r1
	nop
	nop
	nop
	nop
	nop
	nop
	nop
	nop
	rts
	nop

	.align	2
sr_value:	.long	0x400000f0
purge_p2:	.long	purge + 0x20000000
stub_begin:	.long	stub_binary
stub_end:	.long	stub_binary_end
stub_place:	.long	0xac004000
stub_entry:	.long	0x8c004000
oc_array:	.long	0xf4000000
oc_lines:	.long	512
ccr:		.long	0xff00001c
ccr_ici:	.long	0x00000800

	.align	4
stub_binary:
	.incbin	"stub.bin"
	.align	4
stub_binary_end:
