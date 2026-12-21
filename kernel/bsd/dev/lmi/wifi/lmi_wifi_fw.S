/* Embedded K30 Pro QCA6390 firmware blobs (amss20.bin, m3.bin, bd_j1gl.elf, regdb.bin). */
	.section __DATA_CONST,__const
	.p2align 4

	.globl _lmi_qca6390_amss_start
	.globl _lmi_qca6390_amss_end
_lmi_qca6390_amss_start:
	.incbin "firmware/qca6390/amss20.bin"
_lmi_qca6390_amss_end:

	.p2align 4
	.globl _lmi_qca6390_m3_start
	.globl _lmi_qca6390_m3_end
_lmi_qca6390_m3_start:
	.incbin "firmware/qca6390/m3.bin"
_lmi_qca6390_m3_end:

	.p2align 4
	.globl _lmi_qca6390_board_start
	.globl _lmi_qca6390_board_end
_lmi_qca6390_board_start:
	.incbin "firmware/qca6390/bd_j1gl.elf"
_lmi_qca6390_board_end:

	.p2align 4
	.globl _lmi_qca6390_regdb_start
	.globl _lmi_qca6390_regdb_end
_lmi_qca6390_regdb_start:
	.incbin "firmware/qca6390/regdb.bin"
_lmi_qca6390_regdb_end:
