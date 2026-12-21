/*
 * Redmi K30 Pro FT3518 register probe for XNU 12377.
 * The GPIO I2C transport follows Fsasdddd/lmi-uefi-touch-gpu and
 * lanyueliang12/k30pro-ios-por (803f943), under APSL 2.0.
 */
#include <kern/clock.h>
#include <kern/thread.h>
#include <mach/mach_types.h>
#include <machine/machine_routines.h>
#include <pexpert/pexpert.h>
#include <sys/annibale_input.h>
#include <sys/types.h>

#include "lmi-touch-timing.h"

extern void annibale_tl(const char *, ...) __printflike(1, 2);
extern bool lmi_input_handoff_matches(void);
extern void loader_checkpoint(uint64_t);
extern uint64_t loader_stub_slot[4];
extern kern_return_t thread_terminate(thread_t);
extern vm_offset_t ml_io_map(vm_offset_t, vm_size_t);
extern vm_offset_t ml_io_map_wcomb(vm_offset_t, vm_size_t);

#define LMI_TOUCH_PROBE_CHECKPOINT 60u
#define LMI_TLMM_SOUTH 0x0f500000UL
#define LMI_GPIO_SPAN 0x1000UL
#define LMI_GPIO_SDA 36
#define LMI_GPIO_SCL 37
#define LMI_GPIO_RESET 38
#define LMI_GPIO_ENABLE 72
#define FT3518_ADDRESS 0x38u
#define FT3518_CHIP_ID_HIGH 0xa3u
#define FT3518_CHIP_ID_LOW 0x9fu
#define FT3518_DEVICE_MODE 0x00u
#define FT3518_POWER_MODE 0x8cu
#define FT3518_MAX_CONTACTS 10
#define FT3518_REPORT_BYTES (3 + 6 * FT3518_MAX_CONTACTS)
#define FT3518_ACTIVE_PAUSE_MS 1u
#define FT3518_IDLE_PAUSE_MS 2u
#define FT3518_STALE_CONTACT_MS 150u
#define LMI_CMD_DB_BASE 0x80860000UL
#define LMI_CMD_DB_SIZE 0x20000UL
#define LMI_RPMH_BASE 0x18220000UL
#define LMI_RPMH_SIZE 0x10000UL
#define LMI_ACTIVE_TCS 0xd00

enum {
	TCS_IRQ_ENABLE = 0x00 / 4,
	TCS_IRQ_STATUS = 0x04 / 4,
	TCS_IRQ_CLEAR = 0x08 / 4,
	TCS_WAIT = 0x10 / 4,
	TCS_CONTROL = 0x14 / 4,
	TCS_STATUS = 0x18 / 4,
	TCS_COMMAND_ENABLE = 0x1c / 4,
	TCS_FIRST_COMMAND = 0x30 / 4,
	TCS_COMMAND_STRIDE = 20 / 4,
	TCS_ENABLE_BIT = 1u << 16,
	TCS_TRIGGER_BIT = 1u << 24,
};

enum { SDA, SCL, LINE_COUNT };

struct touch_bus {
	volatile uint32_t *registers[LINE_COUNT];
	uint32_t config[LINE_COUNT], value[LINE_COUNT];
};

static void
line_set(const struct touch_bus *bus, unsigned index, bool release)
{
	const uint32_t function = 15u << 2, output_enable = 1u << 9, pull = 3u;
	uint32_t config = (bus->config[index] & ~(function | output_enable | pull)) | pull;

	/* Open drain: drive low or release the line to its pull-up. */
	bus->registers[index][1] = bus->value[index] & ~2u;
	bus->registers[index][0] = config | (release ? 0u : output_enable);
	__asm__ volatile("dsb sy" ::: "memory");
	lmi_touch_edge_delay();
}

static bool
line_high(const struct touch_bus *bus, unsigned index)
{
	return (bus->registers[index][1] & 1u) != 0;
}

static bool
clock_high(const struct touch_bus *bus)
{
	line_set(bus, SCL, true);
	for (unsigned retry = 0; retry < 100; retry++) {
		if (line_high(bus, SCL)) {
			return true;
		}
		lmi_touch_edge_delay();
	}
	return false;
}

static bool
transfer_start(const struct touch_bus *bus)
{
	line_set(bus, SDA, true);
	if (!clock_high(bus) || !line_high(bus, SDA)) {
		return false;
	}
	line_set(bus, SDA, false);
	line_set(bus, SCL, false);
	return true;
}

static void
transfer_stop(const struct touch_bus *bus)
{
	line_set(bus, SCL, false);
	line_set(bus, SDA, false);
	(void)clock_high(bus);
	line_set(bus, SDA, true);
}

static bool
transfer_send(const struct touch_bus *bus, uint8_t value)
{
	for (int bit = 7; bit >= 0; bit--) {
		line_set(bus, SDA, (value & (1u << bit)) != 0);
		if (!clock_high(bus)) {
			return false;
		}
		line_set(bus, SCL, false);
	}
	line_set(bus, SDA, true);
	if (!clock_high(bus)) {
		return false;
	}
	bool ack = !line_high(bus, SDA);
	line_set(bus, SCL, false);
	return ack;
}

static bool
transfer_receive(const struct touch_bus *bus, uint8_t *value, bool last)
{
	uint8_t byte = 0;

	line_set(bus, SDA, true);
	for (unsigned bit = 0; bit < 8; bit++) {
		if (!clock_high(bus)) {
			return false;
		}
		byte = (uint8_t)((byte << 1) | line_high(bus, SDA));
		line_set(bus, SCL, false);
	}
	line_set(bus, SDA, last);
	if (!clock_high(bus)) {
		return false;
	}
	line_set(bus, SCL, false);
	line_set(bus, SDA, true);
	*value = byte;
	return true;
}

static bool
read_registers(const struct touch_bus *bus, uint8_t reg, uint8_t *values, size_t count)
{
	bool ack = transfer_start(bus) &&
	    transfer_send(bus, FT3518_ADDRESS << 1) &&
	    transfer_send(bus, reg) &&
	    transfer_start(bus) &&
	    transfer_send(bus, FT3518_ADDRESS << 1 | 1u);
	for (size_t i = 0; ack && i < count; i++) {
		ack = transfer_receive(bus, &values[i], i == count - 1);
	}
	transfer_stop(bus);
	return ack;
}

static bool
read_register(const struct touch_bus *bus, uint8_t reg, uint8_t *value)
{
	return read_registers(bus, reg, value, 1);
}

static bool
write_register(const struct touch_bus *bus, uint8_t reg, uint8_t value)
{
	bool ack = transfer_start(bus) &&
	    transfer_send(bus, FT3518_ADDRESS << 1) &&
	    transfer_send(bus, reg) && transfer_send(bus, value);
	transfer_stop(bus);
	return ack;
}

struct touch_contact {
	uint32_t x, y;
};

static bool
decode_report(const uint8_t report[FT3518_REPORT_BYTES], struct touch_contact *positions,
    uint32_t *active)
{
	const unsigned count = report[2] & 15u;
	unsigned contacts = 0;
	*active = 0;
	if (count > FT3518_MAX_CONTACTS) {
		return false;
	}
	for (unsigned slot = 0; slot < FT3518_MAX_CONTACTS; slot++) {
		const uint8_t *point = report + 3 + 6 * slot;
		const unsigned finger = point[2] >> 4, event = point[0] >> 6;
		if (finger >= FT3518_MAX_CONTACTS) {
			break;
		}
		if (event == 1) {
			continue;
		}
		if (event == 3 || (*active & (1u << finger)) != 0) {
			return false;
		}
		const unsigned x = ((point[0] & 15u) << 8) | point[1];
		const unsigned y = ((point[2] & 15u) << 8) | point[3];
		if (x > 1079 || y > 2399) {
			return false;
		}
		positions[finger] = (struct touch_contact){ x * 65535u / 1079, y * 65535u / 2399 };
		*active |= 1u << finger;
		contacts++;
	}
	return contacts == count;
}

static void
sample_reports(const struct touch_bus *bus, bool diagnostic)
{
	uint8_t mode = 0xff, previous_power = 0xff;
	bool saved = read_register(bus, FT3518_POWER_MODE, &previous_power);
	bool started = write_register(bus, FT3518_DEVICE_MODE, 0) &&
	    read_register(bus, FT3518_DEVICE_MODE, &mode) && mode == 0 &&
	    write_register(bus, FT3518_POWER_MODE, 1);
	struct touch_contact previous[FT3518_MAX_CONTACTS] = { 0 };
	uint32_t active = 0, acked = 0, valid = 0, idle = 0, posted = 0;
	annibale_tl("LMI FT3518 scan: started=%d mode=%#x\n", started, mode);
	if (!started) {
		return;
	}
	uint64_t last_valid = 0, stale_interval;
	clock_interval_to_absolutetime_interval(FT3518_STALE_CONTACT_MS,
	    NSEC_PER_MSEC, &stale_interval);
	for (unsigned sample = 0; !diagnostic || sample < 180; sample++) {
		uint8_t report[FT3518_REPORT_BYTES];
		uint32_t current = 0;
		struct touch_contact position[FT3518_MAX_CONTACTS];
		/* When idle, avoid transferring all ten slots on an empty report. */
		if (!diagnostic && active == 0 && read_registers(bus, 0, report, 3) &&
		    report[2] == 0) {
			delay_for_interval(FT3518_IDLE_PAUSE_MS, NSEC_PER_MSEC);
			continue;
		}
		const bool received = read_registers(bus, 0, report, sizeof(report));
		const bool decoded = received && decode_report(report, position, &current);
		if (received) {
			acked++;
			if (decoded) {
				valid++;
				idle += current == 0;
				for (unsigned finger = 0; finger < FT3518_MAX_CONTACTS; finger++) {
					const uint32_t bit = 1u << finger;
					if (current & bit) {
						uint32_t type = active & bit ? ANNIBALE_TOUCH_MOVE : ANNIBALE_TOUCH_DOWN;
						if (!diagnostic && type == ANNIBALE_TOUCH_MOVE &&
						    position[finger].x == previous[finger].x &&
						    position[finger].y == previous[finger].y) {
							continue;
						}
						annibale_touch_post(type, finger, position[finger].x, position[finger].y);
						previous[finger] = position[finger];
						if (posted++ < 5) {
							annibale_tl("LMI FT3518 contact: type=%u finger=%u x=%u y=%u\n",
							    type, finger, position[finger].x, position[finger].y);
						}
					} else if (active & bit) {
						annibale_touch_post(ANNIBALE_TOUCH_UP, finger, previous[finger].x, previous[finger].y);
					}
				}
				active = current;
				last_valid = mach_absolute_time();
			}
		}
		/* Release stale contacts if the controller stops returning valid frames. */
		if (!diagnostic && !decoded && active != 0 &&
		    mach_absolute_time() - last_valid >= stale_interval) {
			for (unsigned finger = 0; finger < FT3518_MAX_CONTACTS; finger++) {
				if (active & (1u << finger)) {
					annibale_touch_post(ANNIBALE_TOUCH_UP, finger, previous[finger].x, previous[finger].y);
				}
			}
			active = 0;
		}
		uint32_t pause_ms = diagnostic ? 25 :
		    (active != 0 ? FT3518_ACTIVE_PAUSE_MS : FT3518_IDLE_PAUSE_MS);
		delay_for_interval(pause_ms, NSEC_PER_MSEC);
	}
	for (unsigned finger = 0; finger < FT3518_MAX_CONTACTS; finger++) {
		if (active & (1u << finger)) {
			annibale_touch_post(ANNIBALE_TOUCH_UP, finger, previous[finger].x, previous[finger].y);
		}
	}
	if (saved && previous_power != 0xff) {
		(void)write_register(bus, FT3518_POWER_MODE, previous_power);
	}
	annibale_tl("LMI FT3518 reports: acked=%u valid=%u idle=%u contacts=%u\n",
	    acked, valid, idle, posted);
}

static void
drive_control_pin(volatile uint32_t *pin, uint32_t config, bool high)
{
	pin[1] = high ? 2u : 0u;
	pin[0] = (config & ~(15u << 2)) | (1u << 9);
	__asm__ volatile("dsb sy" ::: "memory");
}

static uint32_t
touch_supply_address(void)
{
	const uint8_t *db = (const uint8_t *)ml_io_map_wcomb(
	    LMI_CMD_DB_BASE, LMI_CMD_DB_SIZE);
	const uint8_t resource[8] = { 'l', 'd', 'o', 'c', '1' };

	if (db == NULL || memcmp(db + 4, "\xdb\x30\x03\x0c", 4) != 0) {
		return 0;
	}
	for (unsigned i = 0; i < 8; i++) {
		const uint8_t *slave = db + 8 + 16 * i;
		uint16_t id, offset, count;
		memcpy(&id, slave, sizeof(id));
		memcpy(&offset, slave + 2, sizeof(offset));
		memcpy(&count, slave + 6, sizeof(count));
		if (id == 0 || count > 512 || 144u + offset + 24u * count > LMI_CMD_DB_SIZE) {
			continue;
		}
		for (unsigned j = 0; j < count; j++) {
			const uint8_t *entry = db + 144u + offset + 24u * j;
			uint32_t address;
			if (memcmp(entry, resource, sizeof(resource)) == 0) {
				memcpy(&address, entry + 16, sizeof(address));
				return ((address >> 16) & 15u) == 4 ? address : 0;
			}
		}
	}
	return 0;
}

static bool
touch_supply_vote(void)
{
	const uint32_t address = touch_supply_address();
	if (address == 0) {
		annibale_tl("LMI FT3518: RPMh ldoc1 resource unavailable\n");
		return false;
	}
	const vm_offset_t rsc = ml_io_map(LMI_RPMH_BASE, LMI_RPMH_SIZE);
	if (rsc == 0) {
		return false;
	}
	volatile uint32_t *tcs = (volatile uint32_t *)(rsc + LMI_ACTIVE_TCS);
	if (tcs[TCS_STATUS] != 1) {
		annibale_tl("LMI FT3518: active TCS busy (status=%x)\n", tcs[TCS_STATUS]);
		return false;
	}

	const uint32_t control = tcs[TCS_CONTROL] & ~(TCS_ENABLE_BIT | TCS_TRIGGER_BIT);
	const uint32_t irq = tcs[TCS_IRQ_ENABLE], wait = tcs[TCS_WAIT];
	const uint32_t enable = tcs[TCS_COMMAND_ENABLE];
	const uint32_t demand[] = { 1800, 1, 7 };
	uint32_t saved[3][3];

	tcs[TCS_CONTROL] &= ~TCS_TRIGGER_BIT;
	__asm__ volatile("dsb sy" ::: "memory");
	tcs[TCS_CONTROL] = control;
	tcs[TCS_COMMAND_ENABLE] = 0;
	tcs[TCS_IRQ_CLEAR] = 1;
	for (unsigned i = 0; i < 3; i++) {
		volatile uint32_t *slot = tcs + TCS_FIRST_COMMAND + i * TCS_COMMAND_STRIDE;
		for (unsigned j = 0; j < 3; j++) {
			saved[i][j] = slot[j];
		}
		slot[0] = 0x10108;
		slot[1] = address + 4 * i;
		slot[2] = demand[i];
	}
	tcs[TCS_WAIT] = 7;
	tcs[TCS_COMMAND_ENABLE] = 7;
	tcs[TCS_IRQ_ENABLE] = irq | 1u;
	__asm__ volatile("dsb sy" ::: "memory");
	tcs[TCS_CONTROL] = TCS_ENABLE_BIT;
	__asm__ volatile("dsb sy" ::: "memory");
	tcs[TCS_CONTROL] = TCS_ENABLE_BIT | TCS_TRIGGER_BIT;
	unsigned retry = 0;
	while ((tcs[TCS_IRQ_STATUS] & 1u) == 0 && retry < 2000) {
		delay_for_interval(100, NSEC_PER_USEC);
		retry++;
	}
	if ((tcs[TCS_IRQ_STATUS] & 1u) == 0) {
		annibale_tl("LMI FT3518: ldoc1 vote timed out\n");
		return false;
	}

	bool complete = true;
	tcs[TCS_CONTROL] = TCS_ENABLE_BIT;
	__asm__ volatile("dsb sy" ::: "memory");
	tcs[TCS_CONTROL] = 0;
	tcs[TCS_COMMAND_ENABLE] = 0;
	tcs[TCS_WAIT] = 0;
	tcs[TCS_IRQ_CLEAR] = 1;
	for (unsigned i = 0; i < 3; i++) {
		volatile uint32_t *slot = tcs + TCS_FIRST_COMMAND + i * TCS_COMMAND_STRIDE;
		complete &= (slot[3] & 0x10100u) == 0x10100u;
		for (unsigned j = 0; j < 3; j++) {
			slot[j] = saved[i][j];
		}
	}
	tcs[TCS_WAIT] = wait;
	tcs[TCS_COMMAND_ENABLE] = enable;
	tcs[TCS_IRQ_ENABLE] = irq;
	tcs[TCS_CONTROL] = control;
	__asm__ volatile("dsb sy" ::: "memory");
	return complete;
}

static bool
probe_after_reset(const struct touch_bus *bus, uint8_t *high, uint8_t *low,
    bool *high_ack, bool *low_ack, bool diagnostic)
{
	volatile uint32_t *reset = (volatile uint32_t *)ml_io_map(
	    LMI_TLMM_SOUTH + LMI_GPIO_RESET * LMI_GPIO_SPAN, LMI_GPIO_SPAN);
	volatile uint32_t *enable = (volatile uint32_t *)ml_io_map(
	    LMI_TLMM_SOUTH + LMI_GPIO_ENABLE * LMI_GPIO_SPAN, LMI_GPIO_SPAN);
	if (reset == NULL || enable == NULL) {
		return false;
	}

	const uint32_t reset_config = reset[0], reset_output = reset[1] & 2u;
	const uint32_t enable_config = enable[0], enable_output = enable[1] & 2u;

	/* Match the legacy GPIO sequence before checking the board's 1.8 V vote. */
	drive_control_pin(reset, reset_config, false);
	drive_control_pin(enable, enable_config, true);
	delay_for_interval(20000, NSEC_PER_USEC);
	const bool supply_ready = touch_supply_vote();
	annibale_tl("LMI FT3518: ldoc1 vote confirmed=%d\n", supply_ready);
	delay_for_interval(25000, NSEC_PER_USEC);
	drive_control_pin(reset, reset_config, true);
	delay_for_interval(200000, NSEC_PER_USEC);
	*high_ack = read_register(bus, FT3518_CHIP_ID_HIGH, high);
	*low_ack = read_register(bus, FT3518_CHIP_ID_LOW, low);
	if (*high_ack && *low_ack && *high == 0x54 && *low == 0x52) {
		sample_reports(bus, diagnostic);
	}

	reset[1] = reset_output;
	reset[0] = reset_config;
	enable[1] = enable_output;
	enable[0] = enable_config;
	__asm__ volatile("dsb sy" ::: "memory");
	return true;
}

static void
lmi_touch_probe_thread(__unused void *context, __unused wait_result_t result)
{
	struct touch_bus bus = { 0 };
	uint8_t high = 0, low = 0;
	bool high_ack = false, low_ack = false;
	bool gpio_sequence = false;
	const bool diagnostic = loader_stub_slot[2] == LMI_TOUCH_PROBE_CHECKPOINT;
	vm_offset_t registers = 0;

	/* This permanent mapping lasts for the single diagnostic boot. */
	if (lmi_touch_timing_ready()) {
		registers = ml_io_map(LMI_TLMM_SOUTH + LMI_GPIO_SDA * LMI_GPIO_SPAN,
		    (LMI_GPIO_SCL - LMI_GPIO_SDA + 1) * LMI_GPIO_SPAN);
	}
	if (registers != 0) {
		bus.registers[SDA] = (volatile uint32_t *)registers;
		bus.registers[SCL] = (volatile uint32_t *)(registers +
		    (LMI_GPIO_SCL - LMI_GPIO_SDA) * LMI_GPIO_SPAN);
		for (unsigned index = 0; index < LINE_COUNT; index++) {
			bus.config[index] = bus.registers[index][0];
			bus.value[index] = bus.registers[index][1];
		}
		high_ack = read_register(&bus, FT3518_CHIP_ID_HIGH, &high);
		low_ack = read_register(&bus, FT3518_CHIP_ID_LOW, &low);
		if (!high_ack || !low_ack) {
			gpio_sequence = probe_after_reset(&bus, &high, &low, &high_ack, &low_ack, diagnostic);
		} else if (high == 0x54 && low == 0x52) {
			sample_reports(&bus, diagnostic);
		}
		for (unsigned index = 0; index < LINE_COUNT; index++) {
			bus.registers[index][1] = bus.value[index] & 2u;
			bus.registers[index][0] = bus.config[index];
		}
		__asm__ volatile("dsb sy" ::: "memory");
	}
	annibale_tl("LMI FT3518 probe: bus=%d gpio-sequence=%d high-ack=%d low-ack=%d chip-id=0x%02x%02x\n",
	    registers != 0, gpio_sequence, high_ack, low_ack, high, low);
	if (diagnostic) {
		loader_checkpoint(LMI_TOUCH_PROBE_CHECKPOINT);
	}
	thread_terminate(current_thread());
}

void
lmi_touch_probe_init(void)
{
	thread_t thread;
	uint32_t enabled = 0;
	const bool diagnostic = loader_stub_slot[2] == LMI_TOUCH_PROBE_CHECKPOINT;
	if (!lmi_input_handoff_matches() ||
	    (!diagnostic && (!PE_parse_boot_argn("lmi_touch", &enabled, sizeof(enabled)) || enabled != 1))) {
		return;
	}
	if (kernel_thread_start(lmi_touch_probe_thread, NULL, &thread) == KERN_SUCCESS) {
		thread_deallocate(thread);
	} else {
		annibale_tl("LMI FT3518 probe: could not start the diagnostic thread\n");
		if (diagnostic) {
			loader_checkpoint(LMI_TOUCH_PROBE_CHECKPOINT);
		}
	}
}
