	.text
	.p2align 2
	.globl _start
_start:
	/* XNU's initial argc frame can be aligned to 8, not 16. */
	mov	x0, sp
	and	sp, x0, #0xfffffffffffffff0
	b	_hello_start
