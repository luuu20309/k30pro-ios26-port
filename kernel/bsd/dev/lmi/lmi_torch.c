/*
 * Redmi K30 Pro (lmi / SM8250) Rear Flashlight (Torch) driver over SPMI Arbiter v5.
 *
 * Adapted from hakios-thyme/src/kernel/bsd/dev/thyme_torch.c & k60pro-ios26
 * redwood_torch.c (APSL 2.0) for SM8250's PM8150L QPNP Flash LED v2 peripheral
 * (SPMI slave 5, peripheral 0xd3 -> PPID 0x5d3; also auto-detects any 0xd3/0xee
 * peripheral reporting TYPE 0x18).
 *
 * Safety invariants (PMIC writes are strictly guarded):
 *   1. Auto-discovers the flash peripheral in the 512-channel SPMI Arbiter v5
 *      table and verifies TYPE == 0x18 and owner == ARB_SYSTEM (0).
 *   2. Every write goes through a single allowlisted function that re-verifies
 *      the arbiter channel ID and reads back the written register; any mismatch
 *      immediately locks out all further writes for the rest of the boot.
 *   3. All SPMI transfers are serialized with lmi_buttons.c via lmi_spmi_lock().
 *   4. While lit, a 10 Hz guard thread checks module fault / over-temp flags,
 *      PMIC temperature alarm, battery temperature (<= 45 C), and max on-time
 *      (torch_max_s, default 30 s, clamped to 120 s).
 *   5. annibale_torch_quiesce() turns the LED off on shutdown/panic.
 *
 * Interfaces:
 *   - /dev/lmi-torch and /dev/redwood-torch (uint32_t level 0..1000)
 *   - sysctl kern.lmi.torch (RW int 0..1000)
 *   - Publishes IODeviceTree:/product/camera "flash" = 1 via lmi_torch_publish_dt()
 */
#include <kern/clock.h>
#include <kern/locks.h>
#include <kern/thread.h>
#include <libkern/libkern.h>
#include <mach/mach_types.h>
#include <machine/machine_routines.h>
#include <miscfs/devfs/devfs.h>
#include <pexpert/pexpert.h>
#include <sys/conf.h>
#include <sys/errno.h>
#include <sys/sysctl.h>
#include <sys/systm.h>
#include <sys/uio.h>

#include "lmi_battery.h"

extern vm_offset_t ml_io_map(vm_offset_t phys_addr, vm_size_t size);
extern kern_return_t thread_terminate(thread_t thread);
extern void annibale_tl(const char *, ...) __printflike(1, 2);

/* ---- SM8250 SPMI PMIC Arbiter v5 ----------------------------------------- */

#define ARB_CORE_PHYS           0x0c440000UL
#define ARB_CORE_SIZE           0x1100UL
#define ARB_CNFG_PHYS           0x0c40a000UL
#define ARB_CNFG_SIZE           0x1000UL
#define ARB_OBSERVER_PHYS       0x0e600000UL
#define ARB_OBSERVER_SIZE       0x10000UL
#define ARB_CHNLS_PHYS          0x0c600000UL
#define ARB_SYSTEM              0

#define ARB_VERSION             0x000
#define ARB_VERSION_5           0x50000000u
#define ARB_VERSION_7           0x70000000u
#define ARB_FEATURES            0x004
#define ARB_CHANNEL(n)          (0x900 + 4 * (n))
#define ARB_OWNER(n)            (0x700 + 4 * (n))
#define ARB_MAX_CHANNELS        512

#define CHANNEL_COMMAND         0x00
#define CHANNEL_STATUS          0x08
#define CHANNEL_WDATA0          0x10
#define OBSERVER_DATA0          0x18
#define OBSERVER_DATA1          0x1c

#define STATUS_DONE             0x1
#define STATUS_FAILURE          0x2
#define STATUS_DENIED           0x4
#define STATUS_DROPPED          0x8

#define COMMAND_WRITE           (0u << 27)
#define COMMAND_READ            (1u << 27)
#define TRANSFER_TIMEOUT_US     2000
#define DROPPED                 "dropped"

/* ---- QPNP Flash LED register definitions --------------------------------- */

#define FLASH_TYPE_REG          0x04
#define FLASH_SUBTYPE_REG       0x05
#define FLASH_TYPE_QPNP         0x18
#define FLASH_SUBTYPE_4CH       0x07    /* PM8350C / PM8550 4-ch leds-qti-flash */

#define FLASH_STATUS1           0x06
#define FLASH_STATUS2           0x07
#define STATUS2_OTST1           0x20
#define STATUS2_OTST2           0x10
#define STATUS2_VPH_LOW         0x01
#define FLASH_INT_RT_STS        0x10
#define RT_STS_FAULT            0x01

/* 4-channel (subtype 0x07) register offsets */
#define QTI_SAFETY_TIMER0       0x3e
#define QTI_ITARGET0            0x42
#define QTI_MODULE_EN           0x46
#define QTI_IRESOLUTION         0x49
#define QTI_STROBE_CTRL0        0x4a
#define QTI_EN_LED_CTRL         0x4e

/* PM8150L QPNP Flash 3-channel (subtype 0x04, verified on lmi ppid=0x5d3 ch=97) */
#define V2_SAFETY_TIMER0        0x40    /* LED0 safety timer (bit 7 = enable; keep clear for torch) */
#define V2_ITARGET0             0x43    /* LED0 current target ([6:0]: (code + 1) * 12.5 mA) */
#define V2_MODULE_EN            0x46    /* BIT(7) = module enable */
#define V2_IRESOLUTION          0x47    /* BIT(0): 0 = 12.5 mA, 1 = 5 mA */
#define V2_STROBE_CTRL0         0x49    /* LED0 strobe ctrl (0x01 = SW strobe; bits [6:4], [2] clear) */
#define V2_EN_LED_CTRL          0x4c    /* BIT(0) = LED0 channel enable */

#define ALARM_SUBTYPE_REG       0x05
#define ALARM_STATUS_REG        0x08

#define TORCH_MAX_MA            125     /* Safe Android torch current (125 mA) */
#define IRES_UA                 12500   /* 12.5 mA per step */
#define TORCH_MAX_ITARGET       9       /* (9 + 1) * 12.5 mA = 125 mA */
#define HOTTEST_BATTERY_C       45

struct torch_periph {
	uint16_t    id;
	uint16_t    channel;
	uint8_t     owner;
	uint8_t     type;
	uint8_t     subtype;
	bool        found;
	bool        writable;
	vm_offset_t write_va;
};

static vm_offset_t t_arb_core, t_arb_cnfg, t_arb_observer;
static struct torch_periph t_flash;
static struct torch_periph t_alarm;

static LCK_GRP_DECLARE(torch_lck_grp, "lmi-torch");
static LCK_MTX_DECLARE(torch_mtx, &torch_lck_grp);

static uint32_t torch_level = 0;        /* 0..1000 */
static uint32_t torch_max_secs = 30;
static uint64_t torch_lit_since = 0;
static bool     torch_broken = false;
static bool     torch_leaving = false;
static bool     torch_ready = false;
static bool     torch_is_4ch = false;

static inline uint32_t
t_rd(vm_offset_t addr)
{
	return *(volatile uint32_t *)addr;
}

static inline void
t_wr(vm_offset_t addr, uint32_t val)
{
	*(volatile uint32_t *)addr = val;
}

static void
t_lock(void)
{
	if (!torch_leaving) {
		lmi_spmi_lock();
	}
}

static void
t_unlock(void)
{
	if (!torch_leaving) {
		lmi_spmi_unlock();
	}
}

static const char *
t_wait_done(vm_offset_t ch)
{
	uint64_t start = mach_absolute_time(), interval;
	uint32_t status;

	nanoseconds_to_absolutetime(TRANSFER_TIMEOUT_US * (uint64_t)NSEC_PER_USEC, &interval);
	do {
		status = t_rd(ch + CHANNEL_STATUS);
	} while (!(status & STATUS_DONE) && mach_absolute_time() - start < interval);

	if (!(status & STATUS_DONE)) {
		return "timeout";
	}
	if (status & STATUS_DENIED) {
		return "denied";
	}
	if (status & STATUS_FAILURE) {
		return "failed";
	}
	if (status & STATUS_DROPPED) {
		return DROPPED;
	}
	return NULL;
}

static const char *
t_spmi_read_once(const struct torch_periph *p, uint8_t reg, uint8_t *bytes, uint32_t count)
{
	vm_offset_t ch = t_arb_observer + 0x10000UL * ARB_SYSTEM + 0x80UL * p->channel;
	const char *err;
	uint32_t data[2];

	if (!p->found || count == 0 || count > 8) {
		return "invalid";
	}
	t_lock();
	t_wr(ch + CHANNEL_COMMAND, COMMAND_READ | ((uint32_t)reg << 4) | (count - 1));
	err = t_wait_done(ch);
	data[0] = t_rd(ch + OBSERVER_DATA0);
	data[1] = count > 4 ? t_rd(ch + OBSERVER_DATA1) : 0;
	t_unlock();
	if (err != NULL) {
		return err;
	}
	for (uint32_t i = 0; i < count; i++) {
		bytes[i] = (uint8_t)(data[i / 4] >> (8 * (i % 4)));
	}
	return NULL;
}

static const char *
t_spmi_read(const struct torch_periph *p, uint8_t reg, uint8_t *bytes, uint32_t count)
{
	const char *err = NULL;

	for (int i = 0; i < 3; i++) {
		err = t_spmi_read_once(p, reg, bytes, count);
		if (err == NULL || strcmp(err, DROPPED) != 0) {
			break;
		}
	}
	return err;
}

static bool
t_reg_allowed(uint8_t reg)
{
	if (torch_is_4ch) {
		return reg == QTI_SAFETY_TIMER0 || reg == QTI_ITARGET0 ||
		       reg == QTI_MODULE_EN || reg == QTI_IRESOLUTION ||
		       reg == QTI_STROBE_CTRL0 || reg == QTI_EN_LED_CTRL;
	}
	return reg == V2_SAFETY_TIMER0 || reg == V2_ITARGET0 ||
	       reg == V2_MODULE_EN || reg == V2_IRESOLUTION ||
	       reg == V2_STROBE_CTRL0 || reg == V2_EN_LED_CTRL;
}

static void
t_give_up(const char *why)
{
	if (!torch_broken) {
		torch_broken = true;
		annibale_tl("torch: %s -- writes disabled for this boot\n", why);
	}
}

static bool
t_put(uint8_t reg, uint8_t val)
{
	const char *err = NULL;
	uint8_t back = 0xff;

	if (torch_broken || !t_reg_allowed(reg) || !t_flash.writable || t_flash.write_va == 0) {
		t_give_up("disallowed or unmapped write");
		return false;
	}
	if (((t_rd(t_arb_core + ARB_CHANNEL(t_flash.channel)) >> 8) & 0xfff) != t_flash.id) {
		t_give_up("arbiter channel changed");
		return false;
	}
	for (int i = 0; i < 3; i++) {
		t_lock();
		t_wr(t_flash.write_va + CHANNEL_WDATA0, val);
		t_wr(t_flash.write_va + CHANNEL_COMMAND, COMMAND_WRITE | ((uint32_t)reg << 4));
		err = t_wait_done(t_flash.write_va);
		t_unlock();
		if (err == NULL || strcmp(err, DROPPED) != 0) {
			break;
		}
	}
	if (err != NULL || (err = t_spmi_read(&t_flash, reg, &back, 1)) != NULL) {
		annibale_tl("torch: write %#x <- %#x failed (%s)\n", reg, val, err);
		t_give_up("spmi write error");
		return false;
	}
	if (back != val) {
		annibale_tl("torch: write %#x <- %#x read back %#x\n", reg, val, back);
		t_give_up("readback mismatch");
		return false;
	}
	return true;
}

static bool
t_put_bits(uint8_t reg, uint8_t mask, uint8_t val)
{
	uint8_t cur = 0;

	if (t_spmi_read(&t_flash, reg, &cur, 1) != NULL) {
		t_give_up("read before rmw failed");
		return false;
	}
	uint8_t next = (uint8_t)((cur & ~mask) | (val & mask));
	return next == cur || t_put(reg, next);
}

static void
t_hw_off(void)
{
	if (!torch_ready || torch_broken || !t_flash.writable) {
		torch_level = 0;
		return;
	}
	uint8_t reg_en = torch_is_4ch ? QTI_EN_LED_CTRL : V2_EN_LED_CTRL;
	uint8_t reg_mod = torch_is_4ch ? QTI_MODULE_EN : V2_MODULE_EN;
	uint8_t reg_itgt = torch_is_4ch ? QTI_ITARGET0 : V2_ITARGET0;

	(void)t_put_bits(reg_en, 0x01, 0x00);
	(void)t_put_bits(reg_mod, 0x80, 0x00);
	(void)t_put(reg_itgt, 0x00);
	torch_level = 0;
	torch_lit_since = 0;
}

static int
t_set_level_locked(uint32_t new_level)
{
	if (new_level > 1000) {
		new_level = 1000;
	}
	if (!torch_ready || !t_flash.writable || torch_broken) {
		return ENXIO;
	}
	if (new_level == 0) {
		if (torch_level != 0) {
			t_hw_off();
			annibale_tl("torch: off\n");
		}
		return 0;
	}

	int temp = lmi_battery_temperature();
	if (temp != -273 && temp > HOTTEST_BATTERY_C) {
		annibale_tl("torch: refused (battery %d C > %d C)\n", temp, HOTTEST_BATTERY_C);
		t_hw_off();
		return EBUSY;
	}

	uint32_t ma = (new_level * TORCH_MAX_MA + 500) / 1000;
	if (ma < 13) {
		ma = 13;
	}
	uint32_t code = (ma * 1000 + IRES_UA / 2) / IRES_UA;
	if (code > 0) {
		code--;
	}
	if (code > TORCH_MAX_ITARGET) {
		code = TORCH_MAX_ITARGET;
	}

	uint8_t reg_timer = torch_is_4ch ? QTI_SAFETY_TIMER0 : V2_SAFETY_TIMER0;
	uint8_t reg_ires = torch_is_4ch ? QTI_IRESOLUTION : V2_IRESOLUTION;
	uint8_t reg_strobe = torch_is_4ch ? QTI_STROBE_CTRL0 : V2_STROBE_CTRL0;
	uint8_t reg_itgt = torch_is_4ch ? QTI_ITARGET0 : V2_ITARGET0;
	uint8_t reg_mod = torch_is_4ch ? QTI_MODULE_EN : V2_MODULE_EN;
	uint8_t reg_en = torch_is_4ch ? QTI_EN_LED_CTRL : V2_EN_LED_CTRL;

	if (!t_put_bits(reg_timer, 0x80, 0x00) ||
	    !t_put_bits(reg_ires, 0x01, 0x00) ||
	    !t_put_bits(reg_strobe, 0x74, 0x00) ||
	    !t_put(reg_itgt, (uint8_t)code) ||
	    !t_put_bits(reg_mod, 0x80, 0x80) ||
	    !t_put_bits(reg_en, 0x01, 0x01)) {
		t_hw_off();
		return EIO;
	}

	if (torch_level == 0) {
		torch_lit_since = mach_absolute_time();
	}
	torch_level = new_level;
	annibale_tl("torch: on level=%u (%u mA, code=%u)\n", new_level, (code + 1) * 125 / 10, code);
	return 0;
}

static bool
t_check_faults(void)
{
	uint8_t st[2] = { 0 }, rt = 0, ast = 0;

	if (t_spmi_read(&t_flash, FLASH_STATUS1, st, 2) != NULL ||
	    t_spmi_read(&t_flash, FLASH_INT_RT_STS, &rt, 1) != NULL) {
		annibale_tl("torch: guard read failed\n");
		return false;
	}
	if ((st[1] & (STATUS2_OTST1 | STATUS2_OTST2 | STATUS2_VPH_LOW)) || (rt & RT_STS_FAULT)) {
		annibale_tl("torch: hardware fault (st1=%#x st2=%#x rt=%#x)\n", st[0], st[1], rt);
		return false;
	}
	if (t_alarm.found && t_spmi_read(&t_alarm, ALARM_STATUS_REG, &ast, 1) == NULL) {
		uint8_t stage = (t_alarm.subtype == 0x08) ? (ast & 0x03) : ((ast >> 4) & 0x07);
		if (stage > 0) {
			annibale_tl("torch: PMIC temp alarm stage %u\n", stage);
			return false;
		}
	}
	int temp = lmi_battery_temperature();
	if (temp != -273 && temp > HOTTEST_BATTERY_C) {
		annibale_tl("torch: battery too hot (%d C)\n", temp);
		return false;
	}
	return true;
}

static void
torch_guard_thread(__unused void *param, __unused wait_result_t result)
{
	for (;;) {
		delay_for_interval(100, NSEC_PER_MSEC);
		lck_mtx_lock(&torch_mtx);
		if (torch_level != 0 && !torch_leaving) {
			uint64_t elapsed_ns = 0;
			absolutetime_to_nanoseconds(mach_absolute_time() - torch_lit_since, &elapsed_ns);
			if (elapsed_ns >= (uint64_t)torch_max_secs * NSEC_PER_SEC) {
				annibale_tl("torch: max duration (%u s) reached, turning off\n", torch_max_secs);
				t_hw_off();
			} else if (!t_check_faults()) {
				t_hw_off();
				t_give_up("thermal/fault guard tripped");
			}
		}
		lck_mtx_unlock(&torch_mtx);
	}
}

/* ---- /dev/lmi-torch & /dev/redwood-torch cdevsw -------------------------- */

static int
torch_open(__unused dev_t dev, __unused int flags, __unused int devtype, __unused struct proc *p)
{
	return 0;
}

static int
torch_close(__unused dev_t dev, __unused int flags, __unused int devtype, __unused struct proc *p)
{
	return 0;
}

static int
torch_read(__unused dev_t dev, struct uio *uio, __unused int ioflag)
{
	uint32_t cur = torch_level;

	if (uio_resid(uio) < (user_ssize_t)sizeof(cur)) {
		return EINVAL;
	}
	return uiomove((caddr_t)&cur, sizeof(cur), uio);
}

static int
torch_write(__unused dev_t dev, struct uio *uio, __unused int ioflag)
{
	uint32_t req = 0;
	int err;

	if (uio_resid(uio) < (user_ssize_t)sizeof(req)) {
		return EINVAL;
	}
	err = uiomove((caddr_t)&req, sizeof(req), uio);
	if (err != 0) {
		return err;
	}
	lck_mtx_lock(&torch_mtx);
	err = t_set_level_locked(req);
	lck_mtx_unlock(&torch_mtx);
	return err;
}

static const struct cdevsw torch_cdevsw = {
	.d_open = torch_open, .d_close = torch_close,
	.d_read = torch_read, .d_write = torch_write,
	.d_ioctl = eno_ioctl, .d_stop = eno_stop, .d_reset = eno_reset,
	.d_select = eno_select, .d_mmap = eno_mmap, .d_strategy = eno_strat,
	.d_type = 0
};

/* ---- sysctl kern.lmi.torch ----------------------------------------------- */

SYSCTL_DECL(_kern_lmi);

static int
sysctl_lmi_torch(__unused struct sysctl_oid *oidp, __unused void *arg1,
    __unused int arg2, struct sysctl_req *req)
{
	int val = (int)torch_level;
	int err = sysctl_handle_int(oidp, &val, 0, req);
	if (err != 0 || req->newptr == USER_ADDR_NULL) {
		return err;
	}
	if (val < 0) {
		val = 0;
	}
	if (val > 1000) {
		val = 1000;
	}
	lck_mtx_lock(&torch_mtx);
	err = t_set_level_locked((uint32_t)val);
	lck_mtx_unlock(&torch_mtx);
	return err;
}

SYSCTL_PROC(_kern_lmi, OID_AUTO, torch, CTLTYPE_INT | CTLFLAG_RW | CTLFLAG_ANYBODY | CTLFLAG_LOCKED,
    NULL, 0, sysctl_lmi_torch, "I", "rear flashlight level 0..1000");

/* ---- Probe & Shutdown ---------------------------------------------------- */

static void
torch_probe_thread(__unused void *param, __unused wait_result_t result)
{
	uint32_t version, channels;
	uint8_t id_bytes[2], regs[16], st[2], rt = 0;

	/* Publish /product/camera flash=1 early so MobileGestalt sees camera-flash=YES. */
	lmi_torch_publish_dt();

	t_arb_core = ml_io_map(ARB_CORE_PHYS, ARB_CORE_SIZE);
	t_arb_cnfg = ml_io_map(ARB_CNFG_PHYS, ARB_CNFG_SIZE);
	t_arb_observer = ml_io_map(ARB_OBSERVER_PHYS, ARB_OBSERVER_SIZE);
	if (t_arb_core == 0 || t_arb_cnfg == 0 || t_arb_observer == 0) {
		annibale_tl("torch: failed to map SPMI arbiter\n");
		goto done;
	}
	version = t_rd(t_arb_core + ARB_VERSION);
	channels = t_rd(t_arb_core + ARB_FEATURES) & 0x7ff;
	if (version < ARB_VERSION_5 || version >= ARB_VERSION_7 || channels == 0) {
		annibale_tl("torch: unsupported arbiter version %#x\n", version);
		goto done;
	}
	if (channels > ARB_MAX_CHANNELS) {
		channels = ARB_MAX_CHANNELS;
	}

	/* Scan all channels for PM8150L flash (0x5d3) or any 0xd3/0xee peripheral with TYPE 0x18. */
	for (uint32_t n = 0; n < channels; n++) {
		uint32_t map = t_rd(t_arb_core + ARB_CHANNEL(n));
		if (map == 0) {
			continue;
		}
		uint16_t ppid = (uint16_t)((map >> 8) & 0xfff);
		uint8_t periph = (uint8_t)(ppid & 0xff);
		if (periph != 0xd3 && periph != 0xee) {
			continue;
		}
		uint8_t owner = (uint8_t)(t_rd(t_arb_cnfg + ARB_OWNER(n)) & 7);
		struct torch_periph cand = { .id = ppid, .channel = (uint16_t)n, .owner = owner, .found = true };
		if (t_spmi_read(&cand, FLASH_TYPE_REG, id_bytes, 2) == NULL) {
			annibale_tl("torch: candidate ch=%u ppid=%#x owner=%u type=%#x subtype=%#x\n",
			    n, ppid, owner, id_bytes[0], id_bytes[1]);
			if (id_bytes[0] == FLASH_TYPE_QPNP && (!t_flash.found || owner == ARB_SYSTEM)) {
				cand.type = id_bytes[0];
				cand.subtype = id_bytes[1];
				cand.writable = (owner == ARB_SYSTEM);
				t_flash = cand;
			}
		}
	}

	if (!t_flash.found) {
		annibale_tl("torch: no QPNP flash LED peripheral (0xd3/0xee type 0x18) found\n");
		goto done;
	}

	/* Find matching PMIC temperature alarm on the same slave (slave << 8 | 0x0a). */
	uint16_t alarm_ppid = (uint16_t)((t_flash.id & 0xf00) | 0x0a);
	for (uint32_t n = 0; n < channels; n++) {
		uint32_t map = t_rd(t_arb_core + ARB_CHANNEL(n));
		if (map != 0 && ((map >> 8) & 0xfff) == alarm_ppid) {
			t_alarm.id = alarm_ppid;
			t_alarm.channel = (uint16_t)n;
			t_alarm.found = true;
			(void)t_spmi_read(&t_alarm, ALARM_SUBTYPE_REG, &t_alarm.subtype, 1);
			break;
		}
	}

	/* Dump initial flash registers (read-only) for hardware verification. */
	bzero(regs, sizeof(regs));
	bzero(st, sizeof(st));
	(void)t_spmi_read(&t_flash, FLASH_STATUS1, st, 2);
	(void)t_spmi_read(&t_flash, FLASH_INT_RT_STS, &rt, 1);
	(void)t_spmi_read(&t_flash, 0x40, regs, 8);
	(void)t_spmi_read(&t_flash, 0x48, regs + 8, 8);
	annibale_tl("torch: found ppid=%#x ch=%u owner=%u type=%#x subtype=%#x st=%02x/%02x rt=%02x "
	    "r40=%02x %02x %02x %02x %02x %02x %02x %02x r48=%02x %02x %02x %02x %02x %02x %02x %02x\n",
	    t_flash.id, t_flash.channel, t_flash.owner, t_flash.type, t_flash.subtype,
	    st[0], st[1], rt,
	    regs[0], regs[1], regs[2], regs[3], regs[4], regs[5], regs[6], regs[7],
	    regs[8], regs[9], regs[10], regs[11], regs[12], regs[13], regs[14], regs[15]);

	torch_is_4ch = (t_flash.subtype == FLASH_SUBTYPE_4CH);
	if (t_flash.writable) {
		t_flash.write_va = ml_io_map(ARB_CHNLS_PHYS + 0x10000UL * t_flash.channel, 0x1000UL);
		if (t_flash.write_va == 0) {
			t_flash.writable = false;
			annibale_tl("torch: failed to map write channel %u\n", t_flash.channel);
		}
	}
	torch_ready = true;

	int major = cdevsw_add(-1, &torch_cdevsw);
	if (major >= 0) {
		(void)devfs_make_node(makedev(major, 0), DEVFS_CHAR, UID_ROOT, GID_WHEEL, 0666, "lmi-torch");
		(void)devfs_make_node(makedev(major, 0), DEVFS_CHAR, UID_ROOT, GID_WHEEL, 0666, "redwood-torch");
		annibale_tl("torch: /dev/lmi-torch & /dev/redwood-torch ready (writable=%d mode=%s)\n",
		    t_flash.writable ? 1 : 0, torch_is_4ch ? "4ch" : "v2");
	}

	/* Optional short boot test if torch_secs=N is passed in boot-args. */
	uint32_t test_secs = 0;
	if (PE_parse_boot_argn("torch_secs", &test_secs, sizeof(test_secs)) && test_secs > 0 && t_flash.writable) {
		if (test_secs > 5) {
			test_secs = 5;
		}
		lck_mtx_lock(&torch_mtx);
		if (t_set_level_locked(1000) == 0) {
			lck_mtx_unlock(&torch_mtx);
			delay_for_interval(test_secs * 1000, NSEC_PER_MSEC);
			lck_mtx_lock(&torch_mtx);
			t_hw_off();
		}
		lck_mtx_unlock(&torch_mtx);
	}

	thread_t guard;
	if (kernel_thread_start(torch_guard_thread, NULL, &guard) == KERN_SUCCESS) {
		thread_deallocate(guard);
	}
done:
	thread_terminate(current_thread());
}

void
annibale_torch_quiesce(void)
{
	torch_leaving = true;
	if (torch_level != 0) {
		t_hw_off();
	}
}

void
lmi_torch_init(void)
{
	uint32_t enabled = 1, max_s = 30;
	thread_t thread;

	if (PE_parse_boot_argn("lmi_torch", &enabled, sizeof(enabled)) && enabled == 0) {
		return;
	}
	if (PE_parse_boot_argn("torch_max_s", &max_s, sizeof(max_s)) && max_s > 0) {
		torch_max_secs = max_s > 120 ? 120 : max_s;
	}
	if (kernel_thread_start(torch_probe_thread, NULL, &thread) == KERN_SUCCESS) {
		thread_deallocate(thread);
	}
}
