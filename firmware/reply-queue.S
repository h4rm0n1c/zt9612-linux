# SPDX-License-Identifier: GPL-2.0-only
#
# Source of zt_fw_reply[] in driver/zt9612.c, which the driver adds to the
# firmware image it downloads, in unused padding.
#
# The MAC puts block acks into a second receive queue (0x210730a0, 756 bytes).
# The firmware reads and empties it (0x610d7d78) only while it sends A-MPDUs of
# its own. The answer to a block ack request from the host stays there, and
# after three of them the queue is full and takes no more, those for A-MPDUs
# included. Empty it after every single frame as well: the confirmation
# (0x610d3d28) calls a function that only returns, now this one. The other
# callers are interrupt handlers, so with interrupts off.
#
# riscv64-unknown-elf-as -march=rv32imc -mabi=ilp32 -o reply.o reply-queue.S
# riscv64-unknown-elf-ld -m elf32lriscv -Ttext=0x610f7f00 \
#	--section-start=.call=0x610d3d28 -o reply.elf reply.o
# riscv64-unknown-elf-objcopy -O binary -j .text reply.elf reply.bin
# the call: riscv64-unknown-elf-objcopy -O binary -j .call reply.elf call.bin
	.option norelax
	.globl _start
_start:	addi	sp, sp, -16
	sw	ra, 12(sp)
	jal	ra, irq_off
	jal	ra, drain
	jal	ra, irq_on
	lw	ra, 12(sp)
	addi	sp, sp, 16
	ret

	.section .call, "ax"
	.option norvc
	jal	ra, _start

	.equ	irq_off, 0x610eea5c
	.equ	irq_on, 0x610eea3c
	.equ	drain, 0x610d7d78
