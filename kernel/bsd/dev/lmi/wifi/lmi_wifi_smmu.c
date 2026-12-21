/* K30 Pro (lmi / SM8250) Apps SMMU context + coherent DMA allocator + GIC MSI
 * mapping for QCA6390 on PCIe0 (stream ID 0x1c01, exact match mask 0x0000).
 * Ported from verified SM8250 thyme_wifi.c / lmi_smmu.c.
 */
#include <kern/clock.h>
#include <kern/locks.h>
#include <libkern/libkern.h>
#include <mach/vm_param.h>
#include <machine/machine_routines.h>
#include <sys/errno.h>
#include <sys/systm.h>
#include <vm/memory_types.h>
#include <vm/vm_kern.h>

extern void annibale_tl(const char *, ...) __printflike(1, 2);
extern vm_offset_t ml_io_map(vm_offset_t, vm_size_t);
extern vm_offset_t ml_io_map_unmappable(vm_offset_t, vm_size_t, unsigned int);
extern uint64_t kvtophys(vm_offset_t);

#define SMMU_PHYS               0x15000000u
#define RADIO_STREAM            0x1c01u
#define RADIO_STREAM_MASK       0x0000u
#define RADIO_ADDRESSES         0xa0000000ull
#define RADIO_ADDRESSES_SIZE    0x10000000ull
#define RADIO_TABLES            256u
#define RADIO_PTE               (3ull | 1ull << 6 | 2ull << 8 | 1ull << 10 | 1ull << 11)
#define RADIO_PTE_DEVICE        (RADIO_PTE | 2ull << 2 | 1ull << 53 | 1ull << 54)
#define RADIO_MSI_REGISTER      0x17a10040ull
#define RADIO_FIRST_SPI         768u
#define PTE_ADDRESS             0x0000fffffffff000ull

#define SMMU_SCR0               0x000
#define SMMU_IDR0               0x020
#define SMMU_IDR1               0x024
#define SMMU_SGFSR              0x048
#define SMMU_SGFSYNR0           0x050
#define SMMU_SGFSYNR1           0x054
#define SMMU_SMR(n)             (0x800 + 4 * (n))
#define SMMU_S2CR(n)            (0xc00 + 4 * (n))
#define SMMU_CBAR(n)            (4 * (n))
#define SMMU_CBAR_STAGE_1       (1u << 16 | 3u << 8 | 0xfu << 12)
#define SMMU_CBA2R(n)           (0x800 + 4 * (n))
#define SMMU_CBA2R_64_BIT       1u
#define SMMU_CB_SCTLR           0x00
#define SMMU_CB_TCR2            0x10
#define SMMU_CB_TTBR0           0x20
#define SMMU_CB_TTBR1           0x28
#define SMMU_CB_TCR             0x30
#define SMMU_CB_MAIR0           0x38
#define SMMU_CB_MAIR1           0x3c
#define SMMU_CB_FSR             0x58
#define SMMU_CB_FAR             0x60
#define SMMU_CB_FSYNR0          0x68
#define SMMU_CB_TLBIASID        0x610
#define SMMU_CB_TLBSYNC         0x7f0
#define SMMU_CB_TLBSTATUS       0x7f4

#define SMMU_SCTLR_ON           (1u << 0 | 1u << 1 | 1u << 2 | 1u << 5 | 1u << 8 | 1u << 12)
#define SMMU_TCR_39_BITS        (25u | 1u << 8 | 1u << 10 | 3u << 12 | 1u << 23)
#define SMMU_TCR2               (1u | 1u << 4 | 7u << 15)
#define SMMU_MAIR0              0xf404ff44u
#define SMMU_FSR_ALL            0xc00001feu

static LCK_GRP_DECLARE(lmi_smmu_lck_grp, "lmi-wifi-smmu");
static LCK_MTX_DECLARE(lmi_smmu_lock, &lmi_smmu_lck_grp);

static struct {
	bool found, on;
	uint32_t page, pages;
	uint32_t match, context;
	uint32_t old_smr, old_s2cr, old_sctlr;
	vm_offset_t base, second, ctx;
	vm_offset_t tables;
	uint32_t table_count;
	uint64_t next;
} rs;

static struct {
	bool valid;
	uint32_t offsets[9], saved[9], cbar, cba2r;
} saved_smmu;

static uint32_t
smmu_rd(vm_offset_t addr)
{
	uint32_t v = *(volatile uint32_t *)addr;
	__asm__ volatile("dmb oshld" ::: "memory");
	return v;
}

static void
smmu_wr(vm_offset_t addr, uint32_t v)
{
	__asm__ volatile("dmb oshst" ::: "memory");
	*(volatile uint32_t *)addr = v;
	__asm__ volatile("dsb sy" ::: "memory");
}

static uint64_t *
radio_table(uint32_t n)
{
	return (uint64_t *)(rs.tables + 4096 * n);
}

static uint64_t *
radio_next(uint64_t *entry)
{
	if (*entry & 1) {
		for (uint32_t i = 0; i < rs.table_count; i++) {
			if (kvtophys((vm_offset_t)radio_table(i)) == (*entry & PTE_ADDRESS)) {
				return radio_table(i);
			}
		}
		return NULL;
	}
	if (rs.table_count == RADIO_TABLES) {
		return NULL;
	}
	uint64_t *t = radio_table(rs.table_count++);
	*entry = kvtophys((vm_offset_t)t) | 3;
	return t;
}

static bool
radio_enter(uint64_t address, uint64_t physical, uint64_t size, uint64_t attributes)
{
	if (rs.tables == 0) {
		if (kmem_alloc(kernel_map, &rs.tables, round_page(4096 * RADIO_TABLES),
		    KMA_KOBJECT | KMA_ZERO | KMA_DATA, VM_KERN_MEMORY_IOKIT) != KERN_SUCCESS) {
			return false;
		}
		rs.table_count = 1;
	}
	for (uint64_t offset = 0; offset < size; offset += 4096) {
		uint64_t at = address + offset;
		uint64_t *l2 = radio_next(&radio_table(0)[(at >> 30) & 0x1ff]);
		uint64_t *l3 = l2 ? radio_next(&l2[(at >> 21) & 0x1ff]) : NULL;
		if (!l3) {
			annibale_tl("LMI SMMU: out of page tables at %#llx\n", at);
			return false;
		}
		l3[(at >> 12) & 0x1ff] = (physical + offset) | attributes;
	}
	for (vm_offset_t line = rs.tables; line < rs.tables + 4096 * RADIO_TABLES; line += 64) {
		__asm__ volatile("dc civac, %0" : : "r"(line) : "memory");
	}
	__asm__ volatile("dsb sy" ::: "memory");
	return true;
}

static bool
radio_tlb_sync(void)
{
	smmu_wr(rs.ctx + SMMU_CB_TLBIASID, rs.context);
	smmu_wr(rs.ctx + SMMU_CB_TLBSYNC, 1);
	for (unsigned us = 0; us < 100000; us++) {
		uint32_t st = smmu_rd(rs.ctx + SMMU_CB_TLBSTATUS);
		if (st == UINT32_MAX) {
			return false;
		}
		if (!(st & 1)) {
			return true;
		}
		delay(1);
	}
	annibale_tl("LMI SMMU: TLB sync timeout\n");
	return false;
}

static bool
radio_space_find(void)
{
	bool used[256] = { false };
	if (!rs.base) {
		rs.base = ml_io_map(SMMU_PHYS, 0x10000);
		if (!rs.base) {
			return false;
		}
	}
	uint32_t scr0 = smmu_rd(rs.base + SMMU_SCR0);
	uint32_t idr0 = smmu_rd(rs.base + SMMU_IDR0);
	uint32_t idr1 = smmu_rd(rs.base + SMMU_IDR1);
	uint32_t matches = idr0 & 0xff, contexts = idr1 & 0xff;
	if (scr0 & (1u << 3)) {
		annibale_tl("LMI SMMU: unsupported 16-bit stream IDs\n");
		return false;
	}
	rs.page = (idr1 >> 31) ? 0x10000 : 0x1000;
	rs.pages = 2u << ((idr1 >> 28) & 7);
	if (2 * rs.pages * rs.page != 0x100000) {
		annibale_tl("LMI SMMU: unexpected geometry %u x %#x\n", rs.pages, rs.page);
		return false;
	}
	rs.match = ~0u;
	for (uint32_t n = 0; n < matches && SMMU_SMR(n) < 0xc00; n++) {
		uint32_t smr = smmu_rd(rs.base + SMMU_SMR(n));
		uint32_t s2cr = smmu_rd(rs.base + SMMU_S2CR(n));
		if (smr >> 31) {
			if ((((smr & 0x7fff) ^ RADIO_STREAM) & ~((smr >> 16) & 0x7fff)) == 0) {
				annibale_tl("LMI SMMU: stream 0x1c01 already owned by SMR%u\n", n);
				return false;
			}
			used[s2cr & 0xff] = true;
		} else if (rs.match == ~0u) {
			rs.match = n;
			rs.old_smr = smr;
			rs.old_s2cr = s2cr;
		}
	}
	for (rs.context = 0; rs.context < contexts && used[rs.context]; rs.context++) {
	}
	if (rs.match == ~0u || rs.context >= contexts) {
		annibale_tl("LMI SMMU: no free match or context\n");
		return false;
	}
	rs.second = ml_io_map(SMMU_PHYS + rs.page, 0x1000);
	rs.ctx = ml_io_map(SMMU_PHYS + (rs.pages + rs.context) * rs.page, 0x1000);
	if (!rs.second || !rs.ctx) {
		return false;
	}
	rs.old_sctlr = smmu_rd(rs.ctx + SMMU_CB_SCTLR);
	if (rs.old_sctlr & 1) {
		annibale_tl("LMI SMMU: context %u already active\n", rs.context);
		return false;
	}
	annibale_tl("LMI SMMU: using SMR%u context=%u (scr0=%#x)\n", rs.match, rs.context, scr0);
	rs.found = true;
	return true;
}

static bool
radio_space_on(void)
{
	uint32_t smr = SMMU_SMR(rs.match), s2cr = SMMU_S2CR(rs.match);
	uint32_t sees = (1u << 31) | (RADIO_STREAM_MASK << 16) | RADIO_STREAM;
	uint64_t root = kvtophys(rs.tables) | ((uint64_t)rs.context << 48);

	smmu_wr(rs.ctx + SMMU_CB_SCTLR, 0);
	smmu_wr(rs.second + SMMU_CBA2R(rs.context), SMMU_CBA2R_64_BIT);
	smmu_wr(rs.second + SMMU_CBAR(rs.context), SMMU_CBAR_STAGE_1);
	smmu_wr(rs.ctx + SMMU_CB_TCR2, SMMU_TCR2);
	smmu_wr(rs.ctx + SMMU_CB_TCR, SMMU_TCR_39_BITS);
	smmu_wr(rs.ctx + SMMU_CB_TTBR0, (uint32_t)root);
	smmu_wr(rs.ctx + SMMU_CB_TTBR0 + 4, (uint32_t)(root >> 32));
	smmu_wr(rs.ctx + SMMU_CB_TTBR1, 0);
	smmu_wr(rs.ctx + SMMU_CB_TTBR1 + 4, 0);
	smmu_wr(rs.ctx + SMMU_CB_MAIR0, SMMU_MAIR0);
	smmu_wr(rs.ctx + SMMU_CB_MAIR1, 0);
	smmu_wr(rs.ctx + SMMU_CB_FSR, SMMU_FSR_ALL);
	if (!radio_tlb_sync()) {
		return false;
	}
	smmu_wr(rs.ctx + SMMU_CB_SCTLR, SMMU_SCTLR_ON);
	rs.on = true;
	smmu_wr(rs.base + s2cr, rs.context);
	smmu_wr(rs.base + smr, sees);

	if (smmu_rd(rs.base + smr) != sees ||
	    (smmu_rd(rs.base + s2cr) & 0x300ff) != rs.context ||
	    !(smmu_rd(rs.ctx + SMMU_CB_SCTLR) & 1) ||
	    smmu_rd(rs.ctx + SMMU_CB_TTBR0) != (uint32_t)root ||
	    smmu_rd(rs.ctx + SMMU_CB_TTBR0 + 4) != (uint32_t)(root >> 32)) {
		annibale_tl("LMI SMMU: programming rejected smr=%#x s2cr=%#x sctlr=%#x\n",
		    smmu_rd(rs.base + smr), smmu_rd(rs.base + s2cr),
		    smmu_rd(rs.ctx + SMMU_CB_SCTLR));
		return false;
	}
	annibale_tl("LMI SMMU: stream 0x1c01 active on context %u (root=%#llx)\n",
	    rs.context, root & PTE_ADDRESS);
	return true;
}

static void
radio_space_off(void)
{
	if (!rs.on) {
		return;
	}
	uint32_t fsr = smmu_rd(rs.ctx + SMMU_CB_FSR);
	uint32_t sgfsr = smmu_rd(rs.base + SMMU_SGFSR);
	if ((fsr & SMMU_FSR_ALL) || sgfsr) {
		annibale_tl("LMI SMMU: fault fsr=%#x far=%#llx sgfsr=%#x synr=%#x/%#x\n",
		    fsr, ((uint64_t)smmu_rd(rs.ctx + SMMU_CB_FAR + 4) << 32) |
		    smmu_rd(rs.ctx + SMMU_CB_FAR), sgfsr,
		    smmu_rd(rs.base + SMMU_SGFSYNR0), smmu_rd(rs.base + SMMU_SGFSYNR1));
	}
	smmu_wr(rs.base + SMMU_SMR(rs.match), rs.old_smr);
	smmu_wr(rs.base + SMMU_S2CR(rs.match), rs.old_s2cr);
	smmu_wr(rs.ctx + SMMU_CB_SCTLR, rs.old_sctlr);
	rs.on = false;
}

int
lmi_wifi_smmu_run(int (*action)(void *), void *context)
{
	lck_mtx_lock(&lmi_smmu_lock);
	if (rs.on || rs.found || rs.next) {
		lck_mtx_unlock(&lmi_smmu_lock);
		return EBUSY;
	}
	int error = EIO;
	if (!radio_space_find() || !radio_enter(RADIO_ADDRESSES, 0, 0, RADIO_PTE)) {
		goto out;
	}
	if (smmu_rd(rs.ctx + SMMU_CB_FSR) & SMMU_FSR_ALL) {
		annibale_tl("LMI SMMU: free context has pending faults\n");
		goto out;
	}
	static const uint32_t offsets[9] = {
		SMMU_CB_SCTLR, SMMU_CB_TCR2, SMMU_CB_TTBR0, SMMU_CB_TTBR0 + 4,
		SMMU_CB_TTBR1, SMMU_CB_TTBR1 + 4, SMMU_CB_TCR, SMMU_CB_MAIR0, SMMU_CB_MAIR1
	};
	for (unsigned i = 0; i < 9; i++) {
		saved_smmu.offsets[i] = offsets[i];
		saved_smmu.saved[i] = smmu_rd(rs.ctx + offsets[i]);
	}
	saved_smmu.cbar = smmu_rd(rs.second + SMMU_CBAR(rs.context));
	saved_smmu.cba2r = smmu_rd(rs.second + SMMU_CBA2R(rs.context));
	saved_smmu.valid = true;

	bool accepted = radio_space_on();
	if (accepted && action) {
		lck_mtx_unlock(&lmi_smmu_lock);
		error = action(context);
		lck_mtx_lock(&lmi_smmu_lock);
	}
	radio_space_off();
	smmu_wr(rs.ctx + SMMU_CB_SCTLR, 0);
	for (unsigned i = 1; i < 9; i++) {
		smmu_wr(rs.ctx + saved_smmu.offsets[i], saved_smmu.saved[i]);
	}
	smmu_wr(rs.second + SMMU_CBAR(rs.context), saved_smmu.cbar);
	smmu_wr(rs.second + SMMU_CBA2R(rs.context), saved_smmu.cba2r);
	smmu_wr(rs.ctx + SMMU_CB_SCTLR, saved_smmu.saved[0]);
	saved_smmu.valid = false;
	if (accepted && !action) {
		error = 0;
	}
out:
	rs.found = false;
	lck_mtx_unlock(&lmi_smmu_lock);
	return error;
}

void
lmi_wifi_smmu_quiesce(void)
{
	if (!saved_smmu.valid) {
		return;
	}
	smmu_wr(rs.base + SMMU_SMR(rs.match), rs.old_smr);
	smmu_wr(rs.base + SMMU_S2CR(rs.match), rs.old_s2cr);
	smmu_wr(rs.ctx + SMMU_CB_SCTLR, 0);
	for (unsigned i = 1; i < 9; i++) {
		smmu_wr(rs.ctx + saved_smmu.offsets[i], saved_smmu.saved[i]);
	}
	smmu_wr(rs.second + SMMU_CBAR(rs.context), saved_smmu.cbar);
	smmu_wr(rs.second + SMMU_CBA2R(rs.context), saved_smmu.cba2r);
	smmu_wr(rs.ctx + SMMU_CB_SCTLR, saved_smmu.saved[0]);
	rs.on = false;
	saved_smmu.valid = false;
}

static bool
lmi_radio_map_internal(uint64_t physical, uint64_t size, uint64_t attributes,
    unsigned long long *address)
{
	size = (size + 4095) & ~4095ull;
	lck_mtx_lock(&lmi_smmu_lock);
	if (rs.next + size > RADIO_ADDRESSES_SIZE) {
		lck_mtx_unlock(&lmi_smmu_lock);
		return false;
	}
	*address = RADIO_ADDRESSES + rs.next;
	rs.next += size;
	bool ok = (rs.found || radio_space_find()) &&
	    radio_enter(*address, physical, size, attributes);
	if (ok && !rs.on) {
		ok = radio_space_on();
	} else if (ok) {
		ok = radio_tlb_sync();
	}
	lck_mtx_unlock(&lmi_smmu_lock);
	return ok;
}

bool
lmi_wifi_radio_map(uint64_t physical, uint64_t size, unsigned long long *address)
{
	return lmi_radio_map_internal(physical, size, RADIO_PTE, address);
}

bool
lmi_wifi_radio_map_at(uint64_t physical, uint64_t size, unsigned long long address)
{
	size = (size + 4095) & ~4095ull;
	lck_mtx_lock(&lmi_smmu_lock);
	if (!size || address < RADIO_ADDRESSES || address + size < address ||
	    address + size > RADIO_ADDRESSES + RADIO_ADDRESSES_SIZE ||
	    address < RADIO_ADDRESSES + rs.next) {
		lck_mtx_unlock(&lmi_smmu_lock);
		return false;
	}
	bool ok = (rs.found || radio_space_find()) &&
	    radio_enter(address, physical, size, RADIO_PTE);
	if (ok) {
		rs.next = address + size - RADIO_ADDRESSES;
		if (!rs.on) {
			ok = radio_space_on();
		} else {
			ok = radio_tlb_sync();
		}
	}
	lck_mtx_unlock(&lmi_smmu_lock);
	return ok;
}

bool
lmi_wifi_radio_msi(unsigned long long *address, uint32_t *data, uint32_t *first_spi)
{
	static unsigned long long page;
	if (page == 0) {
		if (!lmi_radio_map_internal(RADIO_MSI_REGISTER & ~4095ull, 4096,
		    RADIO_PTE_DEVICE, &page)) {
			page = 0;
			return false;
		}
	}
	*address = page + (RADIO_MSI_REGISTER & 4095);
	*data = RADIO_FIRST_SPI + 32;
	if (first_spi) {
		*first_spi = RADIO_FIRST_SPI + 32;
	}
	return true;
}

static void *
alloc_uncached_contig(unsigned long size, uint64_t *physical_out)
{
	vm_offset_t cached = 0, uncached = 0;
	size = round_page(size);
	if (kmem_alloc_contig(kernel_map, &cached, size, 0, 0, 0,
	    KMA_KOBJECT | KMA_ZERO | KMA_DATA, VM_KERN_MEMORY_IOKIT) != KERN_SUCCESS) {
		annibale_tl("LMI Wi-Fi: kmem_alloc_contig(%lu) failed\n", size);
		return NULL;
	}
	uint64_t pa = kvtophys(cached);
	bzero((void *)cached, size);
	for (vm_offset_t line = cached; line < cached + size; line += 64) {
		__asm__ volatile("dc civac, %0" : : "r"(line) : "memory");
	}
	__asm__ volatile("dsb sy" ::: "memory");
	uncached = ml_io_map_unmappable(pa, size, VM_WIMG_WCOMB);
	if (!uncached) {
		return NULL;
	}
	*physical_out = pa;
	return (void *)uncached;
}

void *
lmi_wifi_radio_memory(unsigned long size, unsigned long long *address)
{
	uint64_t pa = 0;
	void *mem = alloc_uncached_contig(size, &pa);
	if (!mem || !lmi_wifi_radio_map(pa, round_page(size), address)) {
		return NULL;
	}
	return mem;
}

void *
lmi_wifi_radio_memory_at(unsigned long size, unsigned long long address)
{
	uint64_t pa = 0;
	void *mem = alloc_uncached_contig(size, &pa);
	if (!mem || !lmi_wifi_radio_map_at(pa, round_page(size), address)) {
		return NULL;
	}
	return mem;
}
