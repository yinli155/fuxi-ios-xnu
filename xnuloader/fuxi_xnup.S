/* Keep the executable and its only XNUP in the same authenticated PE. */
	.section .fxp,"dr"
	.balign 16
	.globl fuxi_xnup_start
fuxi_xnup_start:
	.incbin FUXI_XNUP_PATH
	.globl fuxi_xnup_end
fuxi_xnup_end:
