! the stub's start, at 0x8c004000 where dcload's is: KallistiOS finds dcload's magic at +4 and its syscall at +8
	.section .text.start, "ax"
	.global _start
_start:
	bra	start
	nop
	.long	0xdeadbeef		! (+4: dcload's magic)
	.long	_lucid_syscall		! (+8: its syscall: r4 the command, r5-r7 its parameters)
	.ascii	"LUCD"			! (+12: lucid's, not dcload's: a program's lucid takes the port only from this one)
	.global	_lucid_via
_lucid_via:
	.long	0			! (+16: how the PC is reached, LUCID_VIA_: a program's lucid takes the serial port only if by it)
	.global	_lucid_network
_lucid_network:
	.long	0			! (+20: the network's state, a lucid_net, if there is an adapter: a program's lucid carries it on)

start:
	mov.l	sr_value, r0
	ldc	r0, sr
	mov.l	stack_top, r15
	! .bss zeroed
	mov.l	bss_start, r1
	mov.l	bss_end, r2
	mov	#0, r0
1:	cmp/hs	r2, r1
	bt	2f
	mov.l	r0, @r1
	bra	1b
	add	#4, r1
2:	mov.l	main_address, r0
	jsr	@r0
	nop
3:	bra	3b
	nop

! back from a program (its EXIT syscall): the stub's own stack again, interrupts masked, .bss as it was; r4 the program's exit code
	.global _lucid_restart
_lucid_restart:
	mov.l	sr_value, r0
	ldc	r0, sr
	mov.l	stack_top, r15
	mov.l	after_address, r0
	jsr	@r0
	nop
4:	bra	4b
	nop

! every operand cache line written back and invalidated, then both caches invalidated and on as KallistiOS has them (the BIOS leaves them off:
! the stub too slow for the FIFO): called at its P2 (uncached) address, as the cache's registers and arrays are only touched from there
	.global _lucid_cache_purge
	.align	2
_lucid_cache_purge:
	mov.l	oc_array, r1
	mov.l	oc_lines, r2
	mov	#0, r0
5:	mov.l	r0, @r1			! (a write to an entry with U set writes its line back first)
	add	#32, r1
	dt	r2
	bf	5b
	mov.l	ccr, r1
	mov.l	ccr_on, r0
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

! the BIOS's font syscall, its function (r4 here) in r1: 0 the font's address, 1 its ROM locked (0: it was), 2 unlocked
	.global _lucid_font
	.align	2
_lucid_font:
	mov.l	font_vector, r0
	mov.l	@r0, r0
	jmp	@r0
	mov	r4, r1

	.align	2
sr_value:	.long	0x400000f0	! (privileged, interrupts masked)
stack_top:	.long	0x8c010000
bss_start:	.long	_bss_start
bss_end:	.long	_bss_end
main_address:	.long	_lucid_stub_main
after_address:	.long	_lucid_stub_after
oc_array:	.long	0xf4000000
oc_lines:	.long	512
ccr:		.long	0xff00001c
ccr_on:		.long	0x0000090d	! (ICI | ICE | OCI | CB | OCE: KallistiOS's CCR_DEFAULT)
font_vector:	.long	0x8c0000b4
