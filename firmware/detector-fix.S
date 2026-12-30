# SPDX-License-Identifier: GPL-2.0-only
#
# Source of zt_fw_fix[] in driver/zt9612.c, which the driver adds to the
# firmware image it downloads. It hooks the wait of the baseband tone detector
# (0x610deb0e) where the reading is ready, and sits in unused padding.
#
# During calibration the firmware resets the baseband (0x610de884) before each
# tone. Now and then the receive path stays dead until the next reset: the
# detector finishes as usual, with I = Q = 0. The firmware takes that for the
# lowest power, so the search ends on a wrong value. Reset again and repeat the
# reading: at most 16 times in a row, and 8192 times in all, so that a dead
# receiver cannot hold up MM_START.
#
# After such a reset a reading can also be thousands of times too weak instead
# of zero. The RC code search takes one reading per tone and gives up when a
# ratio is out of order, so there rc_median replaces the function that measures
# one ratio (0x610e1d4e, with its own resets): the median of nine.
#
# 0x610f7ff0: repeats so far. 0x610f7ff4: repeats in a row.
#
# riscv64-unknown-elf-as -march=rv32imc -mabi=ilp32 -o fix.o detector-fix.S
# riscv64-unknown-elf-ld -m elf32lriscv -Ttext=0x610f7f40 -o fix.elf fix.o
# riscv64-unknown-elf-objcopy -O binary fix.elf fix.bin
	.option norelax
	.globl _start
_start:	lui	a5, 0x20005
	lw	a0, -1724(a5)		# 0x20004944/48: I, Q (28 bits)
	lw	a1, -1720(a5)
	lw	a2, -1716(a5)		# 0x2000494c/50: the other pair
	lw	a3, -1712(a5)
	or	a0, a0, a1
	or	a2, a2, a3
	slli	a0, a0, 4
	slli	a2, a2, 4
	lui	a5, %hi(0x610f7ff0)
	beqz	a0, 1f
	bnez	a2, 2f
1:	lw	a4, %lo(0x610f7ff4)(a5)
	li	a3, 16
	bgeu	a4, a3, 2f
	lw	a2, %lo(0x610f7ff0)(a5)
	li	a3, 8192
	bgeu	a2, a3, 2f
	addi	a4, a4, 1
	addi	a2, a2, 1
	sw	a4, %lo(0x610f7ff4)(a5)
	sw	a2, %lo(0x610f7ff0)(a5)
	li	a0, 0
	jal	0x610deaf2		# stop the detector
	jal	0x610de884		# reset the baseband
	j	0x610deb16		# start the detector again
2:	sw	zero, %lo(0x610f7ff4)(a5)
	li	a0, 0			# what the hooked instructions did
	j	0x610deb64

	.globl rc_median
rc_median:				# (a0 band = 0, a1 code) -> a0 ratio
	addi	sp, sp, -64
	sw	ra, 60(sp)
	sw	s0, 56(sp)
	sw	s1, 52(sp)
	mv	s1, a1
	li	s0, 0
1:	li	a0, 0
	mv	a1, s1
	jal	0x610e1d4e
	slli	a5, s0, 2		# insert into the sorted list at sp
	add	a5, a5, sp
2:	beq	a5, sp, 3f
	lw	a4, -4(a5)
	bgeu	a0, a4, 3f
	sw	a4, 0(a5)
	addi	a5, a5, -4
	j	2b
3:	sw	a0, 0(a5)
	addi	s0, s0, 1
	li	a4, 9
	bne	s0, a4, 1b
	lw	a0, 16(sp)
	lw	ra, 60(sp)
	lw	s0, 56(sp)
	lw	s1, 52(sp)
	addi	sp, sp, 64
	ret
