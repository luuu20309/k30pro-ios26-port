/*
 * Redmi K30 Pro SM8250/Adreno 650 register inventory.
 * Board addresses and clock checks follow Fsasdddd/lmi-uefi-touch-gpu,
 * tools/lmi-gpu-probe.c (MIT).
 */

#include <kern/clock.h>
#include <kern/kalloc.h>
#include <libkern/crc.h>
#include <libkern/libkern.h>
#include <mach/mach_types.h>
#include <pexpert/pexpert.h>
#include <sys/types.h>

extern vm_offset_t ml_io_map(vm_offset_t, vm_size_t);
extern void annibale_tl(const char *, ...) __printflike(1, 2);
extern const uint8_t *annibale_image_file(const char *, const char *, uint64_t *, int *);

void lmi_gpu_probe(void);
void lmi_gpu_check_power(void);

#define LMI_GCC_GPU_CLOCK_PHYS   0x171000UL
#define LMI_GCC_GPU_CFG_CLOCK    (0x004 / sizeof(uint32_t))
#define LMI_GCC_GPU_CX_CLOCK     (0x00c / sizeof(uint32_t))
#define LMI_GCC_GPU_GX_CLOCK     (0x018 / sizeof(uint32_t))
#define LMI_GPU_CLOCK_OFF       (1U << 31)
#define LMI_GPU_FUSE_PHYS       0x784000UL
#define LMI_GPU_SPEED_BIN       0x19b
#define LMI_GPU_CC_PHYS         0x3d91000UL
#define LMI_GPU_CX_GDSCR        (0x06c / sizeof(uint32_t))
#define LMI_GPU_AHB_CLOCK       (0x078 / sizeof(uint32_t))
#define LMI_GPU_GMU_CLOCK       (0x098 / sizeof(uint32_t))
#define LMI_GPU_XO_CLOCK        (0x09c / sizeof(uint32_t))
#define LMI_GPU_GMU_RCG_CMD     (0x120 / sizeof(uint32_t))
#define LMI_GPU_GMU_RCG_CFG     (0x124 / sizeof(uint32_t))
#define LMI_GPU_CX_CLOCK_GATE   (0x00c / sizeof(uint32_t))
#define LMI_GPU_CX_HW_STATUS    (0x540 / sizeof(uint32_t))
#define LMI_GPU_CX_POWERED      (1U << 31)
#define LMI_GPU_CX_COLLAPSE     1U
#define LMI_GPU_CC_MAP_SIZE     0x1000UL
#define LMI_GPU_GMU_PHYS        0x3d7e000UL
#define LMI_GPU_TCM_PHYS        0x3d6c000UL
#define LMI_GPU_TCM_MAP_SIZE    0x9000UL
#define LMI_GPU_TCM_BYTES       18404u
#define LMI_GPU_GMU_RESET       (0x000 / sizeof(uint32_t))
#define LMI_GPU_GMU_AO_COUNTER  (0x220 / sizeof(uint32_t))
#define LMI_GPU_SMMU_PHYS       0x3da0000UL
#define LMI_GPU_SMMU_ID0        (0x020 / sizeof(uint32_t))
#define LMI_GPU_SMMU_ID1        (0x024 / sizeof(uint32_t))
#define LMI_GPU_SMMU_GFSR       (0x048 / sizeof(uint32_t))
#define LMI_GPU_CLOCK_VOTE     1u
#define LMI_GPU_RCG_SOURCE_MASK 0x10371fu

void
lmi_gpu_probe(void)
{
	const volatile uint32_t *gcc = (const volatile uint32_t *)ml_io_map(
	    LMI_GCC_GPU_CLOCK_PHYS, LMI_GPU_CC_MAP_SIZE);
	const volatile uint8_t *fuse = (const volatile uint8_t *)ml_io_map(
	    LMI_GPU_FUSE_PHYS, LMI_GPU_CC_MAP_SIZE);

	if (gcc == NULL || fuse == NULL) {
		annibale_tl("lmi Adreno 650: cannot map GCC or speed fuse\n");
		return;
	}
	const uint32_t cfg_clock = gcc[LMI_GCC_GPU_CFG_CLOCK];
	annibale_tl("lmi Adreno 650: bin=%u GCC cfg=%#x cx=%#x gx=%#x\n",
	    (unsigned)((fuse[LMI_GPU_SPEED_BIN] >> 5) & 7), cfg_clock,
	    gcc[LMI_GCC_GPU_CX_CLOCK], gcc[LMI_GCC_GPU_GX_CLOCK]);

	if (cfg_clock & LMI_GPU_CLOCK_OFF) {
		annibale_tl("lmi Adreno 650: GPUCC register clock is off\n");
		return;
	}
	const volatile uint32_t *gpucc = (const volatile uint32_t *)ml_io_map(
	    LMI_GPU_CC_PHYS, LMI_GPU_CC_MAP_SIZE);
	if (gpucc == NULL) {
		annibale_tl("lmi Adreno 650: cannot map GPUCC\n");
		return;
	}
	annibale_tl("lmi Adreno 650: GPUCC cx_gdscr=%#x gmu_clock=%#x\n",
	    gpucc[LMI_GPU_CX_GDSCR], gpucc[LMI_GPU_GMU_CLOCK]);
}

static bool
lmi_gpu_wait_cx(volatile uint32_t *gpucc, bool powered)
{
	for (unsigned tries = 0; tries < 500; tries++) {
		const uint32_t status = gpucc[LMI_GPU_CX_GDSCR] | gpucc[LMI_GPU_CX_HW_STATUS];
		if (((status & LMI_GPU_CX_POWERED) != 0) == powered) {
			return true;
		}
		delay_for_interval(100, NSEC_PER_USEC);
	}
	return false;
}

/* Qualcomm HYP can trap SMMU reads. Use distinct input and output registers. */
static uint32_t
lmi_gpu_read_smmu(const volatile uint32_t *reg)
{
	uint32_t value;
	__asm__ volatile("ldr %w0, [%1]\n\tuxtw %x0, %w0" : "=&r"(value) : "r"(reg) : "memory");
	return value;
}

/* The five TCM blocks in the CRC-pinned GMU image, relative to the TCM mapping. */
static bool
lmi_gpu_check_tcm(volatile uint32_t *tcm, const uint8_t *firmware, uint32_t *saved)
{
	static const struct {
		uint16_t tcm_offset;
		uint16_t file_offset;
		uint16_t length;
	} blocks[] = {
		{ 0x1000, 0x00a0, 0x00c0 },
		{ 0x1200, 0x0170, 0x0140 },
		{ 0x1400, 0x02c0, 0x370c },
		{ 0x5000, 0x9364, 0x0ec0 },
		{ 0x8fdc, 0xa234, 0x0018 },
	};
	unsigned mismatches = 0, restore_mismatches = 0;
	for (unsigned i = 0, cursor = 0; i < sizeof(blocks) / sizeof(blocks[0]); i++) {
		volatile uint32_t *words = tcm + blocks[i].tcm_offset / sizeof(uint32_t);
		const unsigned count = blocks[i].length / sizeof(uint32_t);
		const uint8_t *payload = firmware + blocks[i].file_offset;
		for (unsigned j = 0; j < count; j++) {
			saved[cursor + j] = words[j];
		}
		for (unsigned j = 0; j < count; j++) {
			uint32_t expected;
			memcpy(&expected, payload + j * sizeof(expected), sizeof(expected));
			words[j] = expected;
		}
		__asm__ volatile("dsb sy" ::: "memory");
		for (unsigned j = 0; j < count; j++) {
			uint32_t expected;
			memcpy(&expected, payload + j * sizeof(expected), sizeof(expected));
			mismatches += words[j] != expected;
		}
		for (unsigned j = 0; j < count; j++) {
			words[j] = saved[cursor + j];
		}
		__asm__ volatile("dsb sy" ::: "memory");
		for (unsigned j = 0; j < count; j++) {
			restore_mismatches += words[j] != saved[cursor + j];
		}
		cursor += count;
	}
	annibale_tl("lmi Adreno 650: GMU TCM bytes=%u mismatches=%u restore_mismatches=%u\n",
	    LMI_GPU_TCM_BYTES, mismatches, restore_mismatches);
	return restore_mismatches == 0;
}

static bool
lmi_gpu_vote_clock(volatile uint32_t *reg, bool wait_for_status, bool voted_clock)
{
	*reg |= LMI_GPU_CLOCK_VOTE;
	__asm__ volatile("dsb sy" ::: "memory");
	delay_for_interval(10, NSEC_PER_USEC);
	for (unsigned tries = 0; tries < 100; tries++) {
		const uint32_t status = *reg;
		if ((status & LMI_GPU_CLOCK_VOTE) != 0 &&
		    (!wait_for_status || (status & LMI_GPU_CLOCK_OFF) == 0 ||
		    (voted_clock && (status & 0xf0000000u) == 0x20000000u))) {
			return true;
		}
		delay_for_interval(100, NSEC_PER_USEC);
	}
	return false;
}

/* Called while CX is powered. Leave CM3 in reset and SMMU GR0 read-only. */
static bool
lmi_gpu_check_clocks(volatile uint32_t *gcc, volatile uint32_t *gpucc,
    const volatile uint32_t *gmu, const volatile uint32_t *smmu,
    volatile uint32_t *tcm, const uint8_t *firmware, uint32_t *saved_tcm)
{
	const uint32_t source = gpucc[LMI_GPU_GMU_RCG_CFG];
	if ((source & LMI_GPU_RCG_SOURCE_MASK) != 1u || (gpucc[LMI_GPU_GMU_RCG_CMD] & 1u) != 0) {
		annibale_tl("lmi Adreno 650: GMU clock source is not idle XO, cfg=%#x\n", source);
		return true;
	}

	volatile uint32_t *const clocks[] = {
		&gpucc[LMI_GPU_AHB_CLOCK],
		&gpucc[LMI_GPU_XO_CLOCK],
		&gpucc[LMI_GPU_GMU_CLOCK],
		&gcc[LMI_GCC_GPU_CX_CLOCK],
		&gcc[LMI_GCC_GPU_GX_CLOCK],
	};
	uint32_t saved[sizeof(clocks) / sizeof(clocks[0])];
	unsigned count = 0;
	bool ready = true;
	for (unsigned i = 0; i < sizeof(clocks) / sizeof(clocks[0]); i++) {
		if (i == 3) {
			const uint32_t reset = gmu[LMI_GPU_GMU_RESET];
			const uint32_t start = gmu[LMI_GPU_GMU_AO_COUNTER];
			delay_for_interval(10000, NSEC_PER_USEC);
			const uint32_t delta = gmu[LMI_GPU_GMU_AO_COUNTER] - start;
			annibale_tl("lmi Adreno 650: GMU reset=%#x AO counter delta=%u\n", reset, delta);
			if (reset != 1u || delta == 0) {
				ready = false;
				break;
			}
			if (!lmi_gpu_check_tcm(tcm, firmware, saved_tcm) ||
			    gmu[LMI_GPU_GMU_RESET] != 1u) {
				annibale_tl("lmi Adreno 650: GMU state uncertain after TCM check, retaining clocks\n");
				return false;
			}
		}
		saved[i] = *clocks[i] & LMI_GPU_CLOCK_VOTE;
		count++;
		const bool on = lmi_gpu_vote_clock(clocks[i], i != 0, i >= 3);
		annibale_tl("lmi Adreno 650: clock %u ready=%d status=%#x\n", i, on, *clocks[i]);
		if (!on) {
			ready = false;
			break;
		}
	}
	if (ready) {
		const uint32_t id0 = lmi_gpu_read_smmu(&smmu[LMI_GPU_SMMU_ID0]);
		const uint32_t id1 = lmi_gpu_read_smmu(&smmu[LMI_GPU_SMMU_ID1]);
		const uint32_t fault = lmi_gpu_read_smmu(&smmu[LMI_GPU_SMMU_GFSR]);
		annibale_tl("lmi Adreno 650: SMMU id0=%#x id1=%#x gfsr=%#x\n", id0, id1, fault);
	}

	while (count != 0) {
		count--;
		volatile uint32_t *reg = clocks[count];
		*reg = (*reg & ~LMI_GPU_CLOCK_VOTE) | saved[count];
		__asm__ volatile("dsb sy" ::: "memory");
		delay_for_interval(10, NSEC_PER_USEC);
		if ((*reg & LMI_GPU_CLOCK_VOTE) != saved[count]) {
			annibale_tl("lmi Adreno 650: cannot restore clock %u, retaining its parents\n", count);
			return false;
		}
	}
	annibale_tl("lmi Adreno 650: clock votes restored\n");
	return true;
}

/* Run after the supplemental APFS disk is registered by the Recovery boot. */
void
lmi_gpu_check_power(void)
{
	uint32_t enabled = 0;
	if (!PE_parse_boot_argn("lmi_gpu_check_power", &enabled, sizeof(enabled)) ||
	    (enabled != 1 && enabled != 2)) {
		return;
	}
	static const struct {
		const char *name;
		size_t size;
		uint32_t crc;
	} files[] = {
		{ "a650_gmu.bin", 41548, 0x5c66275c },
		{ "a650_sqe.fw", 31632, 0x1f3285db },
		{ "a650_zap.mdt", 6860, 0x2361d154 },
		{ "a650_zap.b02", 1676, 0x5384b346 },
	};
	const uint8_t *firmware = NULL;
	for (unsigned i = 0; i < sizeof(files) / sizeof(files[0]); i++) {
		uint64_t size = 0;
		const uint8_t *data = annibale_image_file("fw", files[i].name, &size, NULL);
		if (data == NULL || size != files[i].size || crc32(0, data, (size_t)size) != files[i].crc) {
			annibale_tl("lmi Adreno 650: firmware mismatch for %s\n", files[i].name);
			return;
		}
		if (i == 0) {
			firmware = data;
		}
	}
	annibale_tl("lmi Adreno 650: GMU, SQE and ZAP payloads match the K30 Pro firmware\n");

	volatile uint32_t *gcc = (volatile uint32_t *)ml_io_map(
	    LMI_GCC_GPU_CLOCK_PHYS, LMI_GPU_CC_MAP_SIZE);
	if (gcc == NULL || (gcc[LMI_GCC_GPU_CFG_CLOCK] & LMI_GPU_CLOCK_OFF) != 0) {
		annibale_tl("lmi Adreno 650: GPUCC configuration clock unavailable\n");
		return;
	}
	volatile uint32_t *gpucc = (volatile uint32_t *)ml_io_map(LMI_GPU_CC_PHYS, LMI_GPU_CC_MAP_SIZE);
	if (gpucc == NULL) {
		annibale_tl("lmi Adreno 650: cannot map GPUCC for CX power check\n");
		return;
	}
	const volatile uint32_t *gmu = NULL;
	const volatile uint32_t *smmu = NULL;
	volatile uint32_t *tcm = NULL;
	if (enabled == 2) {
		gmu = (const volatile uint32_t *)ml_io_map(LMI_GPU_GMU_PHYS, LMI_GPU_CC_MAP_SIZE);
		smmu = (const volatile uint32_t *)ml_io_map(LMI_GPU_SMMU_PHYS, LMI_GPU_CC_MAP_SIZE);
		tcm = (volatile uint32_t *)ml_io_map(LMI_GPU_TCM_PHYS, LMI_GPU_TCM_MAP_SIZE);
		if (gmu == NULL || smmu == NULL || tcm == NULL) {
			annibale_tl("lmi Adreno 650: cannot map GMU, TCM or SMMU registers\n");
			return;
		}
	}

	const uint32_t original = gpucc[LMI_GPU_CX_GDSCR];
	if ((original & 3u) != LMI_GPU_CX_COLLAPSE ||
	    ((original | gpucc[LMI_GPU_CX_HW_STATUS]) & LMI_GPU_CX_POWERED) != 0 ||
	    (gpucc[LMI_GPU_CX_CLOCK_GATE] & LMI_GPU_CLOCK_OFF) != 0) {
		annibale_tl("lmi Adreno 650: CX power check skipped, GDSCR=%#x HW=%#x gate=%#x\n",
		    original, gpucc[LMI_GPU_CX_HW_STATUS], gpucc[LMI_GPU_CX_CLOCK_GATE]);
		return;
	}
	uint32_t *saved_tcm = NULL;
	if (enabled == 2) {
		saved_tcm = kalloc_data(LMI_GPU_TCM_BYTES, Z_WAITOK);
		if (saved_tcm == NULL) {
			annibale_tl("lmi Adreno 650: cannot allocate GMU TCM snapshot\n");
			return;
		}
	}

	annibale_tl("lmi Adreno 650: requesting CX power\n");
	gpucc[LMI_GPU_CX_GDSCR] = original & ~LMI_GPU_CX_COLLAPSE;
	__asm__ volatile("dsb sy" ::: "memory");
	bool powered = lmi_gpu_wait_cx(gpucc, true);
	uint32_t during = gpucc[LMI_GPU_CX_GDSCR];
	if (enabled == 2) {
		const bool can_collapse = !powered ||
		    lmi_gpu_check_clocks(gcc, gpucc, gmu, smmu, tcm, firmware, saved_tcm);
		kfree_data(saved_tcm, LMI_GPU_TCM_BYTES);
		if (!can_collapse) {
			return;
		}
	}
	gpucc[LMI_GPU_CX_GDSCR] = original;
	__asm__ volatile("dsb sy" ::: "memory");
	bool restored = lmi_gpu_wait_cx(gpucc, false);
	annibale_tl("lmi Adreno 650: CX powered=%d restored=%d, GDSCR %#x -> %#x -> %#x\n",
	    powered, restored, original, during, gpucc[LMI_GPU_CX_GDSCR]);
}
