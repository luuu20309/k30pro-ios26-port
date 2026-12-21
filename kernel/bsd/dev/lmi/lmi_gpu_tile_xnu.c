/* Native XNU bindings for the Redmi K30 Pro Adreno 650 tile diagnostic. */

#include <mach/vm_param.h>
#include <pexpert/pexpert.h>
#include <vm/vm_kern_xnu.h>
#include <vm/vm_protos.h>

extern vm_offset_t ml_io_map(vm_offset_t, vm_size_t);
extern vm_offset_t ml_io_map_wcomb(vm_offset_t, vm_size_t);
extern void annibale_tl(const char *, ...) __printflike(1, 2);
extern void lmi_adreno_run_tile(void);

uint64_t lmi_adreno_kernel_map;
uint64_t lmi_adreno_boot_args;
uint64_t lmi_adreno_page_size;
uint32_t lmi_adreno_page_shift;

struct lmi_adreno_wired_result {
	int status;
	uint64_t address;
};

void lmi_adreno_check_tile(void);
int lmi_adreno_tile_arg(const char *, void *, int);
uint64_t lmi_adreno_io_map(uint64_t, uint64_t);
uint64_t lmi_adreno_map_memory(uint64_t, uint64_t);
void lmi_adreno_log_line(const char *);
void lmi_adreno_log_hex(uint64_t);
struct lmi_adreno_wired_result lmi_adreno_alloc_wired(uint64_t, uint64_t,
    uint64_t, uint32_t, uint64_t, void *);
void lmi_adreno_free_wired(uint64_t, uint64_t, uint64_t);

void
lmi_adreno_check_tile(void)
{
	uint32_t enabled = 0;
	if (!PE_parse_boot_argn("lmi_gpu_test_tile", &enabled, sizeof(enabled)) || enabled != 1) {
		return;
	}
	lmi_adreno_kernel_map = (uint64_t)(uintptr_t)kernel_map;
	lmi_adreno_boot_args = (uint64_t)(uintptr_t)PE_state.bootArgs;
	lmi_adreno_page_size = PAGE_SIZE;
	lmi_adreno_page_shift = PAGE_SHIFT;
	annibale_tl("lmi Adreno 650: starting GPU tile diagnostic\n");
	lmi_adreno_run_tile();
	annibale_tl("lmi Adreno 650: GPU tile diagnostic returned\n");
}

int
lmi_adreno_tile_arg(const char *name, void *value, int size)
{
	if (size == sizeof(uint32_t)) {
		if (strcmp(name, "lmi_gpu") == 0) {
			*(uint32_t *)value = 46; /* Upstream's authenticated tile diagnostic. */
			return 1;
		}
		if (strcmp(name, "lmi_gpu_tile") == 0) {
			*(uint32_t *)value = 1;
			return 1;
		}
	}
	return PE_parse_boot_argn(name, value, size);
}

uint64_t
lmi_adreno_io_map(uint64_t physical, uint64_t size)
{
	return ml_io_map(physical, size);
}

uint64_t
lmi_adreno_map_memory(uint64_t physical, uint64_t size)
{
	return ml_io_map_wcomb(physical, size);
}

void
lmi_adreno_log_line(const char *line)
{
	annibale_tl("%s", line);
}

void
lmi_adreno_log_hex(uint64_t value)
{
	annibale_tl("%016llx\n", (unsigned long long)value);
}

struct lmi_adreno_wired_result
lmi_adreno_alloc_wired(uint64_t map, uint64_t size, uint64_t mask, uint32_t flags,
    uint64_t tag, void *pages)
{
	if (map != lmi_adreno_kernel_map || flags != 0 || tag != VM_KERN_MEMORY_IOKIT ||
	    pages != NULL) {
		return (struct lmi_adreno_wired_result){ .status = KERN_INVALID_ARGUMENT };
	}
	const kmem_guard_t guard = { .kmg_tag = VM_KERN_MEMORY_IOKIT };
	const kmem_return_t allocation = kmem_alloc_guard(kernel_map, size, mask, KMA_NONE, guard);
	return (struct lmi_adreno_wired_result){
		.status = allocation.kmr_return,
		.address = allocation.kmr_return == KERN_SUCCESS ? allocation.kmr_address : 0,
	};
}

void
lmi_adreno_free_wired(uint64_t map, uint64_t address, uint64_t size)
{
	assert(map == lmi_adreno_kernel_map);
	kmem_free(kernel_map, address, size);
}
