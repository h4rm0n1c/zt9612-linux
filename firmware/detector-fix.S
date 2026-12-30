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
# reading: at most 16 times in a row, and 65536 times in all, so that a dead
# receiver cannot hold up MM_START.
#
# After such a reset a reading can also be thousands of times too weak instead
# of zero. The RC code search takes one reading per tone and gives up when a
# ratio is out of order, so there rc_median replaces the function that measures
# one ratio (0x610e1d4e, with its own resets): the median of nine.
#
# Bad resets come in some starts only, and then in all of their calibrations.
# In such a start the driver sets 0x610f7ff8 and calibrates again. Every reading
# is then taken after at least six resets, and accepted when it has at least
# half the amplitude of the strongest one (at most 16 tries): a bad reset only
# makes a reading weaker. With a fixed time between the resets one bad reset is
# often followed by others, so the time varies; the value in 0x610f7ff8 is the
# mask for the length of that wait (63).
#
# 0x610f7fec: extra resets so far. 0x610f7ff0: repeats after a zero reading so far. 0x610f7ff4: tries for this
# reading. 0x610f7ff8: strongest-reading mode. 0x610f7ffc: strongest so far.
#
# riscv64-unknown-elf-as -march=rv32imc -mabi=ilp32 -o fix.o detector-fix.S
# riscv64-unknown-elf-ld -m elf32lriscv -Ttext=0x610f7f40 \
#	--section-start=.rc=0x610f7e90 -o fix.elf fix.o
# riscv64-unknown-elf-objcopy -O binary -j .text fix.elf fix.bin
# riscv64-unknown-elf-objcopy -O binary -j .rc fix.elf rc.bin
	.option norelax
	.globl _start
_start:	lui	a4, 0x20005		# 0x20004944..50: I, Q of two tone detectors
	addi	a5, a4, -1724		# (28 bits)
	li	a1, 4
	lw	a2, 28(sp)		# what 0x610debac was asked to measure
	li	a0, 6
	bne	a2, a0, 0f
	addi	a5, a5, -8		# 0x2000493c/40: the DC estimate
	li	a1, 2
0:	li	a0, 0			# a0: largest |value|
1:	lw	a2, 0(a5)
	slli	a2, a2, 4
	srai	a3, a2, 31
	xor	a2, a2, a3
	bgeu	a0, a2, 2f
	mv	a0, a2
2:	addi	a5, a5, 4
	addi	a1, a1, -1
	bnez	a1, 1b
	lw	a1, -1724(a4)
	lw	a2, -1720(a4)
	lw	a3, -1716(a4)
	lw	a4, -1712(a4)
	or	a1, a1, a2
	or	a3, a3, a4
	slli	a1, a1, 4
	slli	a3, a3, 4
	lui	a5, %hi(0x610f7ff0)
	addi	a5, a5, %lo(0x610f7ff0)
	lw	a4, 4(a5)		# tries
	li	a2, 16
	bgeu	a4, a2, 6f
	beqz	a1, 3f
	bnez	a3, 4f
3:	lw	a2, 0(a5)		# a pair is zero
	srli	a3, a2, 16
	bnez	a3, 6f			# 65536 in all
	addi	a2, a2, 1
	sw	a2, 0(a5)
	j	5f
4:	lw	a2, 8(a5)
	beqz	a2, 6f
	lw	a2, 12(a5)
	bgeu	a2, a0, 7f
	sw	a0, 12(a5)
	mv	a2, a0
7:	li	a3, 5
	bltu	a4, a3, 5f
	srli	a2, a2, 1
	bgeu	a0, a2, 6f
5:	lw	a2, -4(a5)
	addi	a2, a2, 1
	sw	a2, -4(a5)
	addi	a4, a4, 1
	sw	a4, 4(a5)
	lw	a1, 8(a5)
	j	again
6:	sw	zero, 4(a5)
	sw	zero, 12(a5)
	li	a0, 0			# what the hooked instructions did
	j	0x610deb64

	.section .rc, "ax"
again:	li	a0, 0			# a1: mode, a2: count of extra resets
	jal	0x610deaf2		# stop the detector (keeps a1, a2)
	li	a3, 29			# wait 0..mode loops, another time each time
	mul	a2, a2, a3
	and	a2, a2, a1
1:	addi	a2, a2, -1
	bgez	a2, 1b
	jal	0x610de884		# reset the baseband
	j	0x610deb16		# start the detector again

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
