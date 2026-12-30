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
