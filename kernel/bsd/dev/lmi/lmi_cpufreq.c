/*
 * SM8250 hardware CPU performance requests for the K30 Pro.
 * Register layout and non-boost OPP selection follow MiCode lmi-q-oss and
 * Fsasdddd/lmi-uefi-touch-gpu (cc95b64, lmi-cpu-epss.c).
 */
#include <machine/atomic.h>
#include <machine/machine_routines.h>
#include <pexpert/pexpert.h>
#include <sys/types.h>

#define LMI_EPSS_BASE        0x18591000UL
#define LMI_EPSS_STRIDE      0x1000UL
#define LMI_EPSS_ENABLE      0x000
#define LMI_EPSS_FREQ_LUT    0x100
#define LMI_EPSS_PERF_STATE  0x320
#define LMI_EPSS_LUT_ROWS    40
#define LMI_EPSS_DOMAINS     3

struct lmi_cpu_domain {
	volatile uint32_t *regs;
	uint32_t original;
	uint32_t target;
	uint32_t original_khz;
	uint32_t target_khz;
	bool changed;
};

static struct lmi_cpu_domain domains[LMI_EPSS_DOMAINS];

extern void annibale_tl(const char *, ...) __printflike(1, 2);
extern vm_offset_t ml_io_map(vm_offset_t, vm_size_t);
void lmi_cpufreq_init(void);
void lmi_cpufreq_restore(void);

static uint32_t
lmi_epss_khz(uint32_t row)
{
	return row >> 30 ? (row & 0xff) * 19200u : 300000u;
}

static bool
lmi_epss_prepare(struct lmi_cpu_domain *domain, unsigned int index, uint32_t cap_khz)
{
	domain->regs = (volatile uint32_t *)ml_io_map(LMI_EPSS_BASE + index * LMI_EPSS_STRIDE,
	    LMI_EPSS_STRIDE);
	if (domain->regs == NULL || (domain->regs[LMI_EPSS_ENABLE / 4] & 1) == 0) {
		return false;
	}

	uint32_t previous_khz = 0, previous_cores = 0;
	unsigned int rows = 0;
	for (unsigned int i = 0; i < LMI_EPSS_LUT_ROWS; i++) {
		const uint32_t raw = domain->regs[LMI_EPSS_FREQ_LUT / 4 + i];
		const uint32_t khz = lmi_epss_khz(raw);
		const uint32_t cores = (raw >> 16) & 7;
		if (i != 0 && khz == previous_khz && cores == previous_cores) {
			rows = i;
			break;
		}
		previous_khz = khz;
		previous_cores = cores;
		if ((raw >> 30) != 0 && cores == 4 && khz <= cap_khz && khz > domain->target_khz) {
			domain->target = i;
			domain->target_khz = khz;
		}
	}

	domain->original = domain->regs[LMI_EPSS_PERF_STATE / 4];
	if (domain->original >= rows || domain->target_khz == 0) {
		return false;
	}
	domain->original_khz = lmi_epss_khz(domain->regs[LMI_EPSS_FREQ_LUT / 4 + domain->original]);
	return domain->original_khz != 0 && domain->original_khz <= cap_khz;
}

void
lmi_cpufreq_restore(void)
{
	for (unsigned int i = LMI_EPSS_DOMAINS; i != 0; i--) {
		struct lmi_cpu_domain *domain = &domains[i - 1];
		if (!os_atomic_load(&domain->changed, acquire)) {
			continue;
		}
		domain->regs[LMI_EPSS_PERF_STATE / 4] = domain->original;
		__asm__ volatile("dsb sy" ::: "memory");
		const uint32_t actual = domain->regs[LMI_EPSS_PERF_STATE / 4];
		if (actual == domain->original) {
			os_atomic_store(&domain->changed, false, release);
		}
		annibale_tl("lmi cpu: domain %u restore index=%u readback=%u\n",
		    i - 1, domain->original, actual);
	}
}

void
lmi_cpufreq_init(void)
{
	static const uint32_t caps_khz[LMI_EPSS_DOMAINS] = { 1804800, 2419200, 2841600 };
	uint32_t mode = 0;
	if (!PE_parse_boot_argn("lmi_cpu", &mode, sizeof(mode)) || (mode != 1 && mode != 2)) {
		return;
	}

	bool prepared = true;
	for (unsigned int i = 0; i < LMI_EPSS_DOMAINS; i++) {
		struct lmi_cpu_domain *domain = &domains[i];
		const bool valid = lmi_epss_prepare(domain, i, caps_khz[i]);
		prepared &= valid;
		annibale_tl("lmi cpu: domain %u valid=%u original=%u (%u kHz) target=%u (%u kHz)\n",
		    i, valid, domain->original, domain->original_khz, domain->target, domain->target_khz);
	}
	if (!prepared || mode == 1) {
		return;
	}

	for (unsigned int i = 0; i < LMI_EPSS_DOMAINS; i++) {
		struct lmi_cpu_domain *domain = &domains[i];
		if (domain->target_khz <= domain->original_khz) {
			continue;
		}
		/* Publish the restore state before issuing the hardware request. */
		os_atomic_store(&domain->changed, true, release);
		__asm__ volatile("dsb sy" ::: "memory");
		domain->regs[LMI_EPSS_PERF_STATE / 4] = domain->target;
		__asm__ volatile("dsb sy" ::: "memory");
		const uint32_t actual = domain->regs[LMI_EPSS_PERF_STATE / 4];
		annibale_tl("lmi cpu: domain %u requested=%u (%u kHz) readback=%u\n",
		    i, domain->target, domain->target_khz, actual);
		if (actual != domain->target) {
			lmi_cpufreq_restore();
			return;
		}
	}
}
