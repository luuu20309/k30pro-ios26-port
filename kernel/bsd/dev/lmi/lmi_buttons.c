/*
 * Redmi K30 Pro (lmi) power and volume buttons for /dev/annibale-touch.
 * Based on lanyueliang12/k30pro-ios-por, patches/kernel/hakios.buttons.c
 * at 803f943. The original driver and these changes use APSL 2.0.
 *
 * None of the three is a pin of the SoC. They are inputs of the PM8150 power management chip:
 *   power        KPDPWR_N of the PM8150 power-on block
 *   volume down  RESIN_N of the same block
 *   volume up    GPIO6 of the PM8150, pulled up; the key pulls it low
 * The chip sits on the SPMI bus, and the way to that bus is the SoC's "PMIC
 * arbiter": it owns the bus and gives each of the systems on the chip (this one, the modem, the
 * always-on processor, TrustZone...) a set of registers per PMIC peripheral -- a "channel" -- to
 * ask for a transfer with. Reads go through the "observer" channels, which every system has for
 * every peripheral, whoever owns it.
 *
 * The firmware configures the keys before startup. This driver checks the
 * peripheral type and input configuration before reporting key presses. The
 * only write is the arbiter command that requests a register read.
 *
 * What a press is: the PON's "real time status" has a bit per key, set while the key is held
 * (after the block's own debouncing); the GPIO's has the level of the pin. A thread reads the
 * two registers 60 times a second, and a key has changed when two looks in a row say so. A key
 * that reads as held before it has ever been seen released is not believed (a pin that is not
 * what it was taken for must not become a volume key held down for the whole session).
 * No interrupt is used; what one would take is said at the end of this file.
 *
 * The input queue reports power as the side button (ANNIBALE_BUTTON_LOCK).
 *
 * The bring-up is made in steps, each said in the log before it is made. Boot-arg
 * buttons_steps=N stops after the first N:
 *   1  map the arbiter and read its version             (the first access to that block)
 *   2  find the channels of the two peripherals         (reads of the arbiter's tables)
 *   3  ask each peripheral what it is                   (the first transfers on the bus)
 *   4  read how the keys' inputs are set up, and what they say now
 *   5  watch them                                       (the default)
 *
 * Register layouts: Linux drivers/spmi/spmi-pmic-arb.c (arbiter version 5),
 * drivers/input/misc/pm8941-pwrkey.c (the "pmk8350" kind), drivers/pinctrl/qcom/pinctrl-spmi-gpio.c,
 * and the phone's own device tree (qcom,spmi@c440000, power-on@800, gpio_keys).
 */
#include <kern/clock.h>
#include <kern/locks.h>
#include <kern/thread.h>
#include <libkern/libkern.h>
#include <mach/mach_types.h>
#include <pexpert/pexpert.h>
#include <sys/annibale_input.h>
#include <sys/sysctl.h>
#include <sys/systm.h>

#include "lmi_battery.h"

extern vm_offset_t ml_io_map(vm_offset_t phys_addr, vm_size_t size);
extern kern_return_t thread_terminate(thread_t thread);
extern void annibale_tl(const char *, ...) __printflike(1, 2);
extern void loader_checkpoint(uint64_t);
extern uint64_t loader_stub_slot[4];

#define LMI_BUTTONS_DIAGNOSTIC_CHECKPOINT 59u
#define LMI_BUTTONS_DIAGNOSTIC_POLLS 8u

static LCK_GRP_DECLARE(lmi_spmi_lock_group, "lmi-spmi");
static LCK_MTX_DECLARE(lmi_spmi_lock_mtx, &lmi_spmi_lock_group);

void
lmi_spmi_lock(void)
{
	lck_mtx_lock(&lmi_spmi_lock_mtx);
}

void
lmi_spmi_unlock(void)
{
	lck_mtx_unlock(&lmi_spmi_lock_mtx);
}

static inline uint32_t
rd(vm_offset_t address)
{
	return *(volatile uint32_t *)address;
}

static inline void
wr(vm_offset_t address, uint32_t value)
{
	*(volatile uint32_t *)address = value;
}

/* ---- the PMIC arbiter ---------------------------------------------------------------------------- */

#define ARB_CORE_PHYS           0x0c440000UL    /* "core": the version, and which peripheral each channel is */
#define ARB_CORE_SIZE           0x1100UL
#define ARB_CNFG_PHYS           0x0c40a000UL    /* "cnfg": which system owns each channel */
#define ARB_CNFG_SIZE           0x1000UL
#define ARB_OBSERVER_PHYS       0x0e600000UL    /* "obsrvr": 0x10000 per system, 0x80 per channel in it */
#define ARB_OBSERVER_SIZE       0x10000UL       /* ours is the first */
#define ARB_SYSTEM              0               /* who we are to the arbiter: the device tree's "qcom,ee" */

#define ARB_VERSION             0x000
#define ARB_VERSION_5           0x50000000u     /* what follows is version 5's; 7 moved things again */
#define ARB_VERSION_7           0x70000000u
#define ARB_FEATURES            0x004           /* [10:0] the number of channels */
#define ARB_CHANNEL(n)          (0x900 + 4 * (n))       /* core: [19:8] slave and peripheral, [24] interrupts go to the owner */
#define ARB_CHANNEL_INTERRUPTS  (1u << 24)
#define ARB_OWNER(n)            (0x700 + 4 * (n))       /* cnfg: [2:0] the system that may write through channel n */
#define ARB_MAX_CHANNELS        512

#define OBSERVER_COMMAND        0x00
#define OBSERVER_STATUS         0x08
#define OBSERVER_DATA0          0x18            /* the bytes read, the first in the lowest byte */
#define OBSERVER_DATA1          0x1c
#define STATUS_DONE             0x1
#define STATUS_FAILURE          0x2
#define STATUS_DENIED           0x4
#define STATUS_DROPPED          0x8
#define COMMAND_READ            (1u << 27)      /* "extended register read long"; [11:4] register, [2:0] bytes - 1 */
#define READ_TIMEOUT_US         2000            /* a read takes some tens of microseconds */

static vm_offset_t arb_core, arb_cnfg, arb_observer;


struct peripheral {
	const char *    name;
	uint16_t        id;             /* slave << 8 | peripheral: the high byte of its register addresses */
	uint16_t        channel;
	uint16_t        owner;          /* the system that may write through the channel */
	bool            found;
};
/*
 * Where lmi's PMICs keep them, not where the phone this was written for does.
 *
 * The arbiter answers here (version 0x50010000, 512 channels -- see the log of the
 * run that named these), so the bus is not the problem: the peripherals were.
 * lmi's device tree has pmxprairie@8 and pm8150@0, both with a power-on@800, and
 * its volume keys on the PM8150's GPIO -- peripheral 0x8 rather than the POCO's
 * 0x13, and slave 0 rather than slave 1 for the keys.
 *
 *   buttons: no channel of the arbiter is the PMK8350's power-on block (0x13)
 *   buttons: no channel of the arbiter is GPIO6 of the PM7325 (0x18d)
 *
 * pon= and pin= can override both, but the loader's own command line is what the
 * kernel sees and it has neither, so the defaults are what a run uses.
 */
static struct peripheral pon = { .name = "lmi's power-on block (pm8150@0)", .id = 0x008 };   /* registers 0x800 of slave 0 */
/*
 * The keys' GPIO: PM8150's, peripheral 0xC0 (gpio1 is 0xC0 in that PMIC's map; the
 * 0x80 the POCO used is PM7325's). Said out loud in the log, so a wrong guess costs
 * one run rather than a search.
 */
static struct peripheral pin = { .name = "lmi's volume-up GPIO (pm8150@0 gpio6)", .id = 0x0c5 };

/*
 * The volume-up key sits on one of the PM8150's GPIOs and nothing in the device tree this kernel
 * boots with says which, so all eight are watched: whichever goes low is reported once, and the
 * key works from then on whichever it was.
 */
__unused static struct peripheral pins[8] = {
	{ .name = "pm8150 gpio1", .id = 0x0c0 }, { .name = "pm8150 gpio2", .id = 0x0c1 },
	{ .name = "pm8150 gpio3", .id = 0x0c2 }, { .name = "pm8150 gpio4", .id = 0x0c3 },
	{ .name = "pm8150 gpio5", .id = 0x0c4 }, { .name = "pm8150 gpio6", .id = 0x0c5 },
	{ .name = "pm8150 gpio7", .id = 0x0c6 }, { .name = "pm8150 gpio8", .id = 0x0c7 },
};

/* How the reads have gone: said once a minute. */
static struct {
	uint64_t reads, failed, total_ns, longest_ns, last_ns;
} bus;

/* the last status each peripheral gave, for the summary line */
static uint8_t last_pon_status, last_pin_status;

/*
 * Read `count` (1 to 8) registers of a peripheral, from register `reg` on. Returns NULL, or what
 * went wrong.
 */
static const char *
spmi_read(const struct peripheral *p, uint16_t reg, uint8_t *bytes, uint32_t count)
{
	/*
	 * The observer's channel, which is the one that has worked: with it the side
	 * button brought Siri up on this phone, and every read of the power-on block
	 * answered in eight microseconds.
	 *
	 * A run that read through the channel "chnls" instead (0xc600000) stopped at the
	 * first type read with nothing after it -- the two regions do not lay their
	 * command, status and data words out the same way.
	 */
	vm_offset_t channel = arb_observer + 0x10000UL * ARB_SYSTEM + 0x80UL * p->channel;
	uint64_t start, now, interval, taken;
	uint32_t status, data[2];
	const char *problem = NULL;

	nanoseconds_to_absolutetime(READ_TIMEOUT_US * (uint64_t)NSEC_PER_USEC, &interval);
	lmi_spmi_lock();
	start = mach_absolute_time();
	/*
	 * Eight bits, which is all this command word carries: [11:4] of it is the
	 * register, and a wider address shifted into those bits runs off the end --
	 * 0x4000 << 4 lands on bit 18, the register field reads as zero, and the read
	 * that comes back is 0x00's. So the reach of one channel is 0x00..0xff.
	 *
	 * A QPNP block's higher addresses are reached by naming a different peripheral,
	 * not a wider address: the charger at 0x1000 is peripheral 0x10, its next block
	 * at 0x1100 is peripheral 0x11, and so on -- which is why the arbiter's table
	 * lists 0x10 through 0x18 for slave 2.
	 */
	wr(channel + OBSERVER_COMMAND, COMMAND_READ | ((uint32_t)reg & 0xff) << 4 | (count - 1));
	do {
		status = rd(channel + OBSERVER_STATUS);
		now = mach_absolute_time();
	} while (!(status & STATUS_DONE) && now - start < interval);
	if (!(status & STATUS_DONE)) {
		problem = "no answer from the arbiter";
	} else if (status & STATUS_DENIED) {
		problem = "the arbiter refuses";
	} else if (status & STATUS_FAILURE) {
		problem = "the transfer failed (nobody at that address?)";
	} else if (status & STATUS_DROPPED) {
		problem = "the transfer was dropped";
	} else {
		data[0] = rd(channel + OBSERVER_DATA0);
		data[1] = count > 4 ? rd(channel + OBSERVER_DATA1) : 0;
		for (uint32_t i = 0; i < count; i++) {
			bytes[i] = (uint8_t)(data[i / 4] >> (8 * (i % 4)));
		}
	}
	lmi_spmi_unlock();
	absolutetime_to_nanoseconds(now - start, &taken);
	bus.reads++;
	bus.total_ns += taken;
	bus.last_ns = taken;
	if (taken > bus.longest_ns) {
		bus.longest_ns = taken;
	}
	if (problem != NULL) {
		bus.failed++;
	}
	return problem;
}

/*
 * Which channel is that peripheral's. Several can be: one per system that may write to it. As
 * Linux chooses: the first, unless a later one is ours to write through.
 */
static void
find_channel(struct peripheral *p, uint32_t channels)
{
	for (uint32_t n = 0; n < channels; n++) {
		uint32_t map = rd(arb_core + ARB_CHANNEL(n)), owner;

		if (map == 0 || ((map >> 8) & 0xfff) != p->id) {
			continue;
		}
		owner = rd(arb_cnfg + ARB_OWNER(n)) & 7;
		annibale_tl("buttons: channel %u is %s (%#x); written by system %u%s\n", n, p->name, map, owner,
		    (map & ARB_CHANNEL_INTERRUPTS) ? ", which also gets its interrupts" : "");
		if (!p->found || owner == ARB_SYSTEM) {
			p->found = true;
			p->channel = (uint16_t)n;
			p->owner = (uint16_t)owner;
		}
	}
	if (!p->found) {
		annibale_tl("buttons: no channel of the arbiter is %s (slave %u, peripheral %#x)\n", p->name, p->id >> 8, p->id & 0xff);
	}
}

/* PM8150B FG-Gen4 and SMB5, ported from lanyueliang12/k30pro-ios-por's
 * hakios.battery.c (verified on Redmi K30 Pro SM8250) and adapted for iOS 26
 * IOPMPowerSource (powerd).
 *   0x240 (fg-batt-soc@4000):  reg 0x09 = MONOTONIC_SOC (0..255 -> 0..100.00%)
 *   0x241 (fg-batt-info@4100): reg 0xa0..0xa1 = VBATT (u16 LE, 15625/128 uV/LSB)
 *                              reg 0xa2..0xa3 = IBATT (s16 LE, 78125/256 uA/LSB; <0 = charging)
 *   0x210 (chgr@1000):         reg 0x06 & 0x07 = BATTERY_CHARGER_STATUS_1 (0..4 charging, 5 full)
 *                              reg 0x9b = charger/battery temp (deg C)
 *   0x213 (usb@1300):          reg 0x10 bit 4 (0x10) = USBIN_PLUGIN
 */
static struct peripheral battery_soc = { .name = "FG SOC", .id = 0x240 };
static struct peripheral battery_info = { .name = "FG battery info", .id = 0x241 };
static struct peripheral battery_charger = { .name = "SMB5 charger", .id = 0x210 };
static struct peripheral battery_usb = { .name = "SMB5 USB input", .id = 0x213 };

#define FG_MONOTONIC_SOC        0x09
#define FG_VOLTAGE_CURRENT      0xa0
#define SMB5_CHARGE_STATUS      0x06
#define SMB5_CHARGE_MODE_MASK   0x07
#define SMB5_CHGR_TEMP          0x9b
#define SMB5_USB_RT_STATUS      0x10
#define SMB5_USB_PLUGIN         0x10
#define BATTERY_POLL_MS         2000

static int lmi_batt_soc = -1;
static int lmi_batt_voltage_mv = -1;
static int lmi_batt_current_ma = 0;
static int lmi_batt_temp_c = -273;
static int lmi_batt_present = 0;
static int lmi_batt_external = 0;
static int lmi_batt_charging = 0;

SYSCTL_NODE(_kern, OID_AUTO, lmi, CTLFLAG_RW | CTLFLAG_LOCKED, 0, "Redmi K30 Pro (lmi) hardware");
SYSCTL_INT(_kern_lmi, OID_AUTO, battery_soc, CTLFLAG_RD | CTLFLAG_LOCKED,
    &lmi_batt_soc, 0, "battery state of charge, 0..100 percent, or -1 if unknown");
SYSCTL_INT(_kern_lmi, OID_AUTO, battery_voltage_mv, CTLFLAG_RD | CTLFLAG_LOCKED,
    &lmi_batt_voltage_mv, 0, "battery voltage in millivolts");
SYSCTL_INT(_kern_lmi, OID_AUTO, battery_current_ma, CTLFLAG_RD | CTLFLAG_LOCKED,
    &lmi_batt_current_ma, 0, "battery current in milliamps (positive while charging)");
SYSCTL_INT(_kern_lmi, OID_AUTO, battery_temperature_c, CTLFLAG_RD | CTLFLAG_LOCKED,
    &lmi_batt_temp_c, 0, "battery temperature in Celsius (-273 if unknown)");
SYSCTL_INT(_kern_lmi, OID_AUTO, battery_present, CTLFLAG_RD | CTLFLAG_LOCKED,
    &lmi_batt_present, 0, "1 if battery is present");
SYSCTL_INT(_kern_lmi, OID_AUTO, battery_charger_present, CTLFLAG_RD | CTLFLAG_LOCKED,
    &lmi_batt_external, 0, "1 if USB charger is connected");
SYSCTL_INT(_kern_lmi, OID_AUTO, battery_charging, CTLFLAG_RD | CTLFLAG_LOCKED,
    &lmi_batt_charging, 0, "1 while charging");

int
lmi_battery_temperature(void)
{
	return lmi_batt_temp_c;
}

static bool
battery_start(uint32_t channels)
{
	uint32_t enabled = 1;

	/* Enabled by default on lmi; pass lmi_battery=0 to disable. */
	if (PE_parse_boot_argn("lmi_battery", &enabled, sizeof(enabled)) && enabled == 0) {
		return false;
	}
	find_channel(&battery_soc, channels);
	find_channel(&battery_info, channels);
	find_channel(&battery_charger, channels);
	find_channel(&battery_usb, channels);
	if (!battery_soc.found) {
		annibale_tl("battery: FG SOC channel (0x240) not found in SPMI arbiter\n");
		return false;
	}
	annibale_tl("battery: PM8150B FG-Gen4 ready (soc=%u info=%u chgr=%u usb=%u)\n",
	    battery_soc.channel, battery_info.found ? battery_info.channel : 0xffff,
	    battery_charger.found ? battery_charger.channel : 0xffff,
	    battery_usb.found ? battery_usb.channel : 0xffff);
	return true;
}

static void
battery_poll(void)
{
	struct lmi_battery_sample sample = { 0 };
	uint8_t msoc_raw = 0, info[4] = { 0 }, usb_rt = 0, chgr_st = 0xff, temp = 25;
	static int last_logged_soc = -1;
	static int last_logged_ext = -1;
	static int last_logged_status = -1;

	if (spmi_read(&battery_soc, FG_MONOTONIC_SOC, &msoc_raw, 1) != NULL) {
		return;
	}
	sample.present = true;
	sample.percent_hundredths = (int32_t)(((uint32_t)msoc_raw * 10000u + 127u) / 255u);
	sample.percent = (uint32_t)((sample.percent_hundredths + 50) / 100);
	if (sample.percent > 100) {
		sample.percent = 100;
	}

	if (battery_info.found &&
	    spmi_read(&battery_info, FG_VOLTAGE_CURRENT, info, sizeof(info)) == NULL) {
		uint16_t v_raw = (uint16_t)info[0] | ((uint16_t)info[1] << 8);
		int16_t i_raw = (int16_t)((uint16_t)info[2] | ((uint16_t)info[3] << 8));
		int64_t qcom_ua = ((int64_t)i_raw * 78125LL) / 256LL;

		sample.voltage_mv = (uint32_t)((((uint64_t)v_raw * 15625ULL) >> 7) / 1000ULL);
		/* Qualcomm FG IBATT is negative while charging; Apple IOPMPowerSource uses positive. */
		sample.current_ma = (int32_t)((-qcom_ua) / 1000LL);
	}
	if (battery_charger.found) {
		(void)spmi_read(&battery_charger, SMB5_CHGR_TEMP, &temp, 1);
		(void)spmi_read(&battery_charger, SMB5_CHARGE_STATUS, &chgr_st, 1);
	}
	sample.temperature_hundredths = (int32_t)temp * 100;

	if (battery_usb.found &&
	    spmi_read(&battery_usb, SMB5_USB_RT_STATUS, &usb_rt, 1) == NULL) {
		sample.external = (usb_rt & SMB5_USB_PLUGIN) != 0;
	}
	if (sample.external) {
		uint8_t mode = chgr_st & SMB5_CHARGE_MODE_MASK;
		if (mode == 5 || msoc_raw == 255) {
			sample.status = 4;      /* POWER_SUPPLY_STATUS_FULL */
			sample.full = true;
		} else if (mode <= 4 || sample.current_ma > 0) {
			sample.status = 1;      /* POWER_SUPPLY_STATUS_CHARGING */
		} else {
			sample.status = 3;      /* POWER_SUPPLY_STATUS_NOT_CHARGING */
		}
		/* Keep charging bolt on while plugged in and not discharging (matches RedwoodBattery.cpp). */
		sample.charging = true;
	} else {
		sample.status = 2;              /* POWER_SUPPLY_STATUS_DISCHARGING */
		sample.charging = false;
	}

	lmi_batt_soc = (int)sample.percent;
	lmi_batt_voltage_mv = (int)sample.voltage_mv;
	lmi_batt_current_ma = sample.current_ma;
	lmi_batt_temp_c = (int)temp;
	lmi_batt_present = sample.present ? 1 : 0;
	lmi_batt_external = sample.external ? 1 : 0;
	lmi_batt_charging = sample.charging ? 1 : 0;

	if (last_logged_soc != (int)msoc_raw || last_logged_ext != (int)sample.external ||
	    last_logged_status != sample.status) {
		last_logged_soc = (int)msoc_raw;
		last_logged_ext = (int)sample.external;
		last_logged_status = sample.status;
		annibale_tl("battery: FG msoc=%u (%u%%) V=%u mV I=%d mA T=%u C usb=%d status=%d\n",
		    msoc_raw, sample.percent, sample.voltage_mv, sample.current_ma,
		    temp, sample.external ? 1 : 0, sample.status);
	}
	lmi_battery_publish(&sample);
}

/* ---- the two peripherals ------------------------------------------------------------------------- */

/* every peripheral of these PMICs */
#define REG_TYPE                0x04
#define REG_SUBTYPE             0x05
#define REG_RT_STATUS           0x10            /* the inputs as they are now */
#define REG_INT_SET_TYPE        0x11            /* interrupts: a bit per input in each of these */
#define REG_INT_POLARITY_HIGH   0x12
#define REG_INT_POLARITY_LOW    0x13
#define REG_INT_ENABLED         0x15
#define REG_INT_LATCHED         0x18
#define REG_INT_PENDING         0x19

/* the power-on block, of the kind that is split in two ("generation 3"): this is its half for the operating system */
#define PON_TYPE                0x01
#define PON_SUBTYPE_PM8150      0x04            /* the PM8150's, as on thyme: same layout as the PMK8350's */
#define PON_SUBTYPE_HLOS        0x09
/*
 * The bits of PON_RT_STS (0x10), not those of the interrupt registers.
 *
 * Linux's pm8941-pwrkey.h and qpnp-power-on.c:
 *
 *   PON_RT_STS       0x10
 *   PON_KPDPWR_N     BIT(0)   0x01   the side button
 *   PON_RESIN_N      BIT(1)   0x02   volume down
 *   PON_USBIN_VALID  BIT(2)   0x04
 *   PON_DCIN_VALID   BIT(3)   0x08
 *   PON_VBAT_DET     BIT(4)   0x10
 *
 * 0x80 and 0x40 (what this used) are not in that register at all: they belong to
 * PON_KPDPWR / PON_RESIN's own interrupt blocks. With them the poll never saw a key
 * -- a thousand reads, every one of them "released":
 *
 *   buttons: so far 0 presses ...; now none held; 1006 reads of the bus, 6 us each, 0 failed
 *
 * and the status it did read, 0x4, is the phone's charger being plugged in (an
 * observation: the run was made with the cable attached).
 */
#define PON_KPDPWR              0x01            /* PON_RT_STS: KPDPWR_N */
#define PON_RESIN               0x02            /* PON_RT_STS: RESIN_N */

/* a GPIO of the low or medium voltage kind */
#define GPIO_TYPE               0x10
#define GPIO_SUBTYPE_LV         0x10
#define GPIO_SUBTYPE_MV_VIN3    0x13            /* 0x10 to 0x13: one layout */
#define GPIO_LEVEL              0x01            /* in the status */
#define GPIO_REG_MODE           0x40            /* [1:0]: 0 input, 1 output, 2 both, 3 analog */
#define GPIO_REG_SUPPLY         0x41
#define GPIO_REG_PULL           0x42            /* [2:0]: 0 to 3 up (30, 1.5, 31.5 uA, 1.5 with a boost), 4 down, 5 none */
#define GPIO_REG_ENABLE         0x46            /* [7] */

#define POLL_MS                 16
#define MINUTE_TICKS            (60 * 1000 / POLL_MS)

static struct button {
	const char *    name;
	uint32_t        record;         /* ANNIBALE_BUTTON_* */
	bool            usable;         /* its input is what it was taken for */
	bool            live;           /* it has been seen released */
	bool            last;           /* the look before this one */
	bool            down;           /* as reported */
	uint64_t        since;          /* when it went down */
	uint32_t        presses;
} power = { .name = "power", .record = ANNIBALE_BUTTON_LOCK },
    volume_up = { .name = "volume up", .record = ANNIBALE_BUTTON_VOLUME_UP },
    volume_down = { .name = "volume down", .record = ANNIBALE_BUTTON_VOLUME_DOWN };

/* "12.345 s (08:13:05.918 UTC)": since boot as in the log's own stamps, and as the daemons' lines have it */
static void
now_text(char *text, size_t size, uint64_t now)
{
	clock_sec_t seconds;
	clock_usec_t micro;
	uint64_t up;

	absolutetime_to_nanoseconds(now, &up);
	clock_get_calendar_microtime(&seconds, &micro);
	snprintf(text, size, "%llu.%03llu s (%02u:%02u:%02u.%03u UTC)", up / NSEC_PER_SEC, up / NSEC_PER_MSEC % 1000,
	    (unsigned)(seconds / 3600 % 24), (unsigned)(seconds / 60 % 60), (unsigned)(seconds % 60), (unsigned)(micro / 1000));
}

static void
button_look(struct button *b, bool pressed)
{
	uint64_t now = mach_absolute_time(), held;
	bool steady = pressed == b->last;
	char when[64];

	b->last = pressed;
	if (!b->usable || !steady) {
		return;
	}
	if (!b->live) {
		if (!pressed) {
			b->live = true;
			annibale_tl("buttons: %s is released now: believed from here on\n", b->name);
		}
		return;
	}
	if (pressed == b->down) {
		return;
	}
	b->down = pressed;
	now_text(when, sizeof(when), now);
	if (pressed) {
		b->since = now;
		b->presses++;
		annibale_tl("buttons: %s PRESSED at %s\n", b->name, when);
	} else {
		absolutetime_to_nanoseconds(now - b->since, &held);
		annibale_tl("buttons: %s released at %s, after %llu ms\n", b->name, when, held / NSEC_PER_MSEC);
	}
	annibale_touch_post(pressed ? ANNIBALE_BUTTON_DOWN : ANNIBALE_BUTTON_UP, b->record, 0, 0);
}

/* One look at both peripherals. */
static void
buttons_poll(void)
{
	static unsigned said;
	const char *problem;
	uint8_t status;

	if (power.usable || volume_down.usable) {
		problem = spmi_read(&pon, REG_RT_STATUS, &status, 1);
		if (problem == NULL) {
			last_pon_status = status;
			button_look(&power, status & PON_KPDPWR);
			button_look(&volume_down, status & PON_RESIN);
		} else if (said < 8) {
			said++;
			annibale_tl("buttons: reading %s: %s\n", pon.name, problem);
		}
	}
	if (volume_up.usable) {
		problem = spmi_read(&pin, REG_RT_STATUS, &status, 1);
		if (problem == NULL) {
			last_pin_status = status;
			button_look(&volume_up, !(status & GPIO_LEVEL));
		} else if (said < 8) {
			said++;
			annibale_tl("buttons: reading %s: %s\n", pin.name, problem);
		}
	}
}

/* Step 3: is each peripheral what the registers above are those of? */
static bool
identify(const struct peripheral *p, uint8_t type, uint8_t subtype_from, uint8_t subtype_to)
{
	const char *problem;
	uint8_t is[2];

	if (!p->found) {
		return false;
	}
	annibale_tl("buttons: next: read the type of %s through channel %u (2 registers, 0x%02x04)\n", p->name, p->channel, p->id & 0xff);
	problem = spmi_read(p, REG_TYPE, is, 2);
	if (problem != NULL) {
		annibale_tl("buttons: %s: %s\n", p->name, problem);
		return false;
	}
	annibale_tl("buttons: %s says type %#x, subtype %#x (the read took %llu us)\n", p->name, is[0], is[1], bus.last_ns / 1000);
	if (is[0] != type || is[1] < subtype_from || is[1] > subtype_to) {
		annibale_tl("buttons: ... which is not what this driver knows (type %#x, subtype %#x to %#x): left alone\n", type,
		    subtype_from, subtype_to);
		return false;
	}
	return true;
}

/* Step 4 for the power-on block: nothing to check but what it says now; its interrupt setup goes to the log. */
static void
pon_inputs(void)
{
	const char *problem;
	uint8_t r[8], more[2];

	annibale_tl("buttons: next: read the status and the interrupt setup of %s (registers 0x0810 to 0x0819)\n", pon.name);
	problem = spmi_read(&pon, REG_RT_STATUS, r, 8);
	if (problem == NULL) {
		problem = spmi_read(&pon, REG_INT_LATCHED, more, 2);
	}
	if (problem != NULL) {
		annibale_tl("buttons: %s: %s\n", pon.name, problem);
		return;
	}
	annibale_tl("buttons: power-on block: status %#x (power %s, volume down %s); interrupts: edge %#x, high %#x, low %#x, "
	    "enabled %#x, latched %#x, pending %#x\n", r[0], (r[0] & PON_KPDPWR) ? "HELD" : "released",
	    (r[0] & PON_RESIN) ? "HELD" : "released", r[REG_INT_SET_TYPE - REG_RT_STATUS], r[REG_INT_POLARITY_HIGH - REG_RT_STATUS],
	    r[REG_INT_POLARITY_LOW - REG_RT_STATUS], r[REG_INT_ENABLED - REG_RT_STATUS], more[0], more[1]);
	power.usable = volume_down.usable = true;
	power.last = r[0] & PON_KPDPWR;
	volume_down.last = r[0] & PON_RESIN;
}

/* Step 4 for the pin: it is volume up only if it is an input with a pull-up, and switched on. */
static void
pin_input(void)
{
	const char *problem;
	uint8_t c[8], status = 0;
	unsigned mode, pull;

	annibale_tl("buttons: next: read the setup and the level of %s (registers 0xc540 to 0xc547, 0xc510)\n", pin.name);
	problem = spmi_read(&pin, GPIO_REG_MODE, c, 8);
	if (problem == NULL) {
		problem = spmi_read(&pin, REG_RT_STATUS, &status, 1);
	}
	if (problem != NULL) {
		annibale_tl("buttons: %s: %s\n", pin.name, problem);
		return;
	}
	mode = c[0] & 3;
	pull = c[GPIO_REG_PULL - GPIO_REG_MODE] & 7;
	annibale_tl("buttons: volume up's pin: mode %u (%s), supply %u, pull %u (%s), %s; registers 0x40.. = %02x %02x %02x %02x %02x %02x "
	    "%02x %02x; level %s\n", mode, mode == 0 ? "input" : mode == 1 ? "output" : mode == 2 ? "input and output" : "analog",
	    c[GPIO_REG_SUPPLY - GPIO_REG_MODE] & 7, pull, pull < 4 ? "up" : pull == 4 ? "down" : "none",
	    (c[GPIO_REG_ENABLE - GPIO_REG_MODE] & 0x80) ? "enabled" : "DISABLED", c[0], c[1], c[2], c[3], c[4], c[5], c[6], c[7],
	    (status & GPIO_LEVEL) ? "high (released)" : "LOW (held)");
	if (mode != 0 || pull >= 4 || !(c[GPIO_REG_ENABLE - GPIO_REG_MODE] & 0x80)) {
		annibale_tl("buttons: volume up's pin is not an enabled input with a pull-up. Making it one is a write to the PMIC, "
		    "which this driver does not do: volume up is left alone\n");
		return;
	}
	volume_up.usable = true;
	volume_up.last = !(status & GPIO_LEVEL);
}

/*
 * The raw register values go in too, so a key that is pressed at the wrong moment
 * (a logged run is ten seconds long) can be told apart from one the driver cannot
 * see: power's status is 0x01 while the side button is held and 0x02 while volume
 * down is, and volume up's level is 0 while its key is held.
 */
static void
say_summary(void)
{
	annibale_tl("buttons: so far %u presses of power, %u of volume up, %u of volume down; now%s%s%s%s; "
	    "PON_RT_STS %#x (power %s, vol-down %s), GPIO_RT_STS %#x (vol-up %s); "
	    "%llu reads, %llu us each (longest %llu), %llu failed\n",
	    power.presses, volume_up.presses, volume_down.presses,
	    power.down ? " power" : "", volume_up.down ? " volume-up" : "", volume_down.down ? " volume-down" : "",
	    (power.down || volume_up.down || volume_down.down) ? " held" : " none held",
	    last_pon_status, (last_pon_status & PON_KPDPWR) ? "HELD" : "released",
	    (last_pon_status & PON_RESIN) ? "HELD" : "released",
	    last_pin_status, (last_pin_status & GPIO_LEVEL) ? "released" : "HELD",
	    bus.reads, bus.reads ? bus.total_ns / bus.reads / 1000 : 0, bus.longest_ns / 1000, bus.failed);
}

static void
buttons_thread(void *parameter, __unused wait_result_t result)
{
	uint32_t steps = (uint32_t)(uintptr_t)parameter, version, channels;
	bool pon_known, pin_known;
	bool diagnostic = loader_stub_slot[2] == LMI_BUTTONS_DIAGNOSTIC_CHECKPOINT;

	annibale_tl("buttons: step 1: map the PMIC arbiter (%#lx, %#lx, %#lx) and read its version\n", ARB_CORE_PHYS, ARB_CNFG_PHYS,
	    ARB_OBSERVER_PHYS);
	arb_core = ml_io_map(ARB_CORE_PHYS, ARB_CORE_SIZE);
	arb_cnfg = ml_io_map(ARB_CNFG_PHYS, ARB_CNFG_SIZE);
	arb_observer = ml_io_map(ARB_OBSERVER_PHYS, ARB_OBSERVER_SIZE);
	/*
	 * A mapping that did not take is read as address zero: check before touching it.
	 * (The run that stopped here never printed the line below, which is what a read
	 * of an unmapped page looks like from the log's side -- nothing after it.)
	 */
	if (arb_core == 0 || arb_cnfg == 0 || arb_observer == 0) {
		annibale_tl("buttons: a mapping did not take (core %#lx, cnfg %#lx, observer %#lx): no buttons\n",
		    arb_core, arb_cnfg, arb_observer);
		goto out;
	}
	version = rd(arb_core + ARB_VERSION);
	channels = rd(arb_core + ARB_FEATURES) & 0x7ff;
	annibale_tl("buttons: PMIC arbiter version %#x, %u channels\n", version, channels);
	if (version < ARB_VERSION_5 || version >= ARB_VERSION_7) {
		annibale_tl("buttons: this driver knows version 5 of the arbiter only: no buttons\n");
		goto out;
	}
	if (channels == 0 || channels > ARB_MAX_CHANNELS) {
		channels = ARB_MAX_CHANNELS;
	}
	if (steps < 2) {
		goto out;
	}

	annibale_tl("buttons: step 2: look through the arbiter's table for the channels of the two peripherals\n");
	find_channel(&pon, channels);
	find_channel(&pin, channels);
	if (steps < 3) {
		goto out;
	}

	annibale_tl("buttons: step 3: the first transfers on the SPMI bus\n");
	/*
	 * Either subtype: the PM8150's power-on block and the PMK8350's have one layout
	 * between them, and this board may carry either. lmi's device tree names
	 * pmxprairie@8 and pm8150@0, both with a power-on@800.
	 */
	pon_known = identify(&pon, PON_TYPE, PON_SUBTYPE_PM8150, PON_SUBTYPE_HLOS);
	pin_known = identify(&pin, GPIO_TYPE, GPIO_SUBTYPE_LV, GPIO_SUBTYPE_MV_VIN3);
	if (steps < 4) {
		goto out;
	}

	annibale_tl("buttons: step 4: how the keys' inputs are set up\n");
	if (pon_known) {
		pon_inputs();
	}
	if (pin_known) {
		pin_input();
	}
	if (!power.usable && !volume_up.usable) {
		annibale_tl("buttons: nothing that can be read: no buttons\n");
		goto out;
	}
	if (power.last || volume_down.last || volume_up.last) {
		annibale_tl("buttons: a key reads as held before anything was watched:%s%s%s. It is not reported until it has been "
		    "seen released\n", power.last ? " power" : "", volume_up.last ? " volume-up" : "",
		    volume_down.last ? " volume-down" : "");
	}
	/* (a key that is released now is believed at once) */
	power.live = power.usable && !power.last;
	volume_down.live = volume_down.usable && !volume_down.last;
	volume_up.live = volume_up.usable && !volume_up.last;
	if (steps < 5) {
		goto out;
	}

	annibale_tl("buttons: step 5: watching%s%s%s, every %u ms: power is the side button\n", power.usable ? " power" : "",
	    volume_up.usable ? " volume-up" : "", volume_down.usable ? " volume-down" : "", POLL_MS);
	bool watch_battery = !diagnostic && battery_start(channels);
	for (unsigned tick = 1;; tick++) {
		buttons_poll();
		if (watch_battery && (tick == 1 || tick % (BATTERY_POLL_MS / POLL_MS) == 0)) {
			battery_poll();
		}
		if (diagnostic && tick == LMI_BUTTONS_DIAGNOSTIC_POLLS) {
			break;
		}
		/*
		 * Soon, and then every minute.
		 *
		 * This used to say its summary at ten seconds and then once a minute; logged
		 * runs of this port are ten seconds long (checkpoint 63), so the only summary
		 * that could ever appear was the ten-second one -- and none did, because the
		 * loop never got that far. The tenth pass is 160 ms in: if the reads work at
		 * all, that line says so, and if they do not, it says what they cost.
		 */
		/*
		 * Every two seconds, and a few early ones.
		 *
		 * A logged run is ten seconds long, so a minute's cadence is useless here and
		 * the ten-second one came too late to see a key pressed while the boot was
		 * still going. Two seconds gives five lines a run, each with the read count
		 * and the presses so far -- enough to tell "the reads work and nobody pressed
		 * anything" from "a press was missed".
		 */
		if (tick == 10 || tick % MINUTE_TICKS == 0) {
			say_summary();
		}
		if (bus.failed >= 1000 && bus.failed * 2 > bus.reads) {
			annibale_tl("buttons: more than half of %llu reads have failed: giving up\n", bus.reads);
			break;
		}
		/*
		 * delay_for_interval(), and not a wait.
		 *
		 * assert_wait_timeout()+thread_block() is the shape the Wi-Fi's interrupt
		 * thread uses, but there it runs on a thread that was started for it; here it
		 * ended in a stackshot the moment the first wait was taken (** Stackshot
		 * Succeeded **, 5342 bytes, and no line after step 3). The interval is 16 ms
		 * and the reads take eight microseconds, so the spinning this costs is small
		 * next to a crash; the poll is kept as it was.
		 */
		delay_for_interval(POLL_MS, NSEC_PER_MSEC);
	}
out:
	if (diagnostic) {
		annibale_tl("LMI buttons: power=%d volume-down=%d volume-up=%d reads=%llu failures=%llu\n",
		    power.usable, volume_down.usable, volume_up.usable, bus.reads, bus.failed);
		loader_checkpoint(LMI_BUTTONS_DIAGNOSTIC_CHECKPOINT);
	}
	if (steps < 5) {
		annibale_tl("buttons: stopping here (buttons_steps=%u)\n", steps);
	}
	thread_terminate(current_thread());
}

bool
lmi_input_handoff_matches(void)
{
	return PE_state.video.v_baseAddr == 0x9c000000ULL &&
	       PE_state.video.v_width == 1080 && PE_state.video.v_height == 2400 &&
	       PE_state.video.v_rowBytes == 4320 && PE_state.video.v_depth == 32;
}

/* Called once after the input device has been published on lmi. */
void
lmi_buttons_init(void)
{
	uint32_t enabled = 0, steps = 5;
	thread_t thread;

	if (!lmi_input_handoff_matches()) {
		return;
	}
	if (loader_stub_slot[2] != LMI_BUTTONS_DIAGNOSTIC_CHECKPOINT) {
		if (!PE_parse_boot_argn("lmi_buttons", &enabled, sizeof(enabled)) || enabled != 1) {
			return;
		}
		PE_parse_boot_argn("buttons_steps", &steps, sizeof(steps));
	}
	if (steps < 1 || steps > 5) {
		return;
	}
	if (kernel_thread_start(buttons_thread, (void *)(uintptr_t)steps, &thread) == KERN_SUCCESS) {
		thread_deallocate(thread);
	} else {
		annibale_tl("lmi buttons: could not start the polling thread\n");
	}
}

/*
 * What interrupts would take, instead of looking 60 times a second:
 *
 *   - The arbiter has one interrupt line for all the PMICs' peripherals ("periph_irq": through the
 *     power domain controller's pin 1 to the interrupt controller's SPI 481). This kernel has no
 *     driver that takes a hardware interrupt other than the timer's so far; that is the first
 *     thing to add (a handler registered for one more interrupt of the GICv3 the kernel already
 *     drives, and that line unmasked and set to level, high).
 *   - Per channel, the arbiter has an enable bit ("ACC_ENABLE"), a status and a clear register
 *     (in the "chnls" region: 0x100, 0x104, 0x108 of 0x10000 per channel), and per system a
 *     summary of which channels have something. Those are writes to the arbiter, not to a PMIC.
 *   - But the peripheral must be told to raise them as well: for each key a bit in "interrupt
 *     type" (edge), "polarity high" and "polarity low" (both edges), and "enable set". Those are
 *     WRITES TO THE PMIC -- to the power-on block for power and volume down, to the GPIO for
 *     volume up -- unless the firmware has left them set; step 4 prints what it finds there.
 *     After an interrupt the peripheral's latched status is cleared by another write to it.
 *   - Only the system that owns a peripheral's channel gets its interrupts (step 2 prints the
 *     owners).
 * Looking costs two reads of some tens of microseconds each, 60 times a second (the minute's
 * summary line says what they really take), so the reason to want interrupts would not be
 * processor time; it would be a system that sleeps and is to be woken by a key, and this one
 * does not sleep.
 */
