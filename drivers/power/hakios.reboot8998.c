/*
 * Where the OnePlus 6T (fajita) lands when iOS restarts it: iOS again, as always, or the phone's own boot loader's
 * fastboot, the way Android's `reboot bootloader` does it. A root process asks for it first:
 *
 *   sysctl kern.hakios.reboot_to=bootloader   the next restart of iOS lands in ABL's fastboot ("fastboot" says the same)
 *   sysctl kern.hakios.reboot_to=normal       (the default) the restart is left as it is: iOS again
 *
 * (The HakiReboot app of hakios-fajita, apps/HakiReboot, asks through its root helper, then has launchd restart.)
 *
 * How. ABL reads the PM8998's PON_SOFT_RB_SPARE (register 0x8f of the power-on block, 0x800 of slave 0) when the phone
 * starts, and stays in its fastboot for 2 << 1 in bits [7:1]: Linux's reboot-mode for these phones (pm8998.dtsi:
 * mode-bootloader = <0x2>, mode-recovery = <0x1>; qcom-pon.c writes the mode shifted by one, under GENMASK(7, 1)), and
 * U-Boot's fb_bl here ("pmic write 0x88f 0x04; reset"), which lands this phone in fastboot since the first runs. ABL
 * takes it from there (a reboot from its fastboot starts the slot again), and the installed U-Boot
 * (hakios-fajita-install.env) writes 0 there before every boot of HakiOS: the restart after that one is iOS's again.
 *
 * When. At the very end of a restart: halt_all_cpus, for a phone that booted by itself (halt_psci=1), just before
 * PSCI's SYSTEM_RESET (psci_system_power calls hakios_reboot_to_apply). The sysctl only finds the arbiter's channel
 * and reads through it, so that a request that cannot be kept is refused at once (ENODEV), not found out at the end.
 *
 * Writing to a PMIC is not like writing anywhere else (hakios.torch8998.c, hakios.haptic8998.c, whose arbiter code
 * this is): here it is one register of one block, its bits [7:1] only (bit 0 kept, as Linux keeps it), one value
 * (2 << 1), through the one channel of the arbiter that is this system's (the 6T's power-on block has three: the
 * buttons' log says channel 172 is ours, 1 and 16 other systems'), and read back. Nothing is written otherwise: not
 * for "normal", not for a power-off (a phone switched off and on again starts as it always does), not for a run
 * from a Mac (halt_psci=0: the run goes back to the loader, and that U-Boot has set the register to fastboot
 * already), and not when the arbiter is busy at that moment (the restart is then iOS's, and the log says so).
 * Recovery is not offered: HakiOS's slot starts U-Boot, so ABL's recovery mode would only start HakiOS again
 * (Android's recovery is in the other slot).
 *
 * Status: NOT YET RUN ON THE PHONE. Known from the phone: the channel (buttons: "channel 172 is the power-on block
 * (buttons_pon) (0x1000800); written by system 0"), and that 0x04 there lands in ABL's fastboot (U-Boot's fb_bl).
 */
#include <kern/clock.h>
#include <kern/locks.h>
#include <libkern/libkern.h>
#include <mach/mach_types.h>
#include <machine/atomic.h>
#include <machine/machine_routines.h>
#include <pexpert/pexpert.h>
#include <stdbool.h>
#include <sys/errno.h>
#include <sys/proc.h>
#include <sys/sysctl.h>
#include <sys/systm.h>

extern vm_offset_t ml_io_map(vm_offset_t phys_addr, vm_size_t size);
extern void loader_log_putc(char c);
extern void hakios_spmi_lock(void);
extern void hakios_spmi_unlock(void);
extern bool hakios_spmi_trylock(void);

void hakios_reboot_to_apply(bool reset);

SYSCTL_DECL(_kern_hakios);

static int say(const char *format, ...) __printflike(1, 2);

/* every line to the loader's log as well (what a run from a Mac shows), and to the console */
static int
say(const char *format, ...)
{
	char line[240];
	va_list list;
	int length;

	va_start(list, format);
	length = vsnprintf(line, sizeof(line), format, list);
	va_end(list);
	for (const char *c = line; *c != 0; c++) {
		loader_log_putc(*c);
	}
	printf("%s", line);
	return length;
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

/* ---- the PMIC arbiter (version 5), as hakios.haptic8998.c has it ------------------------------------------------- */

#define ARB_CORE_PHYS           0x0c440000UL    /* the version, and which peripheral each channel is */
#define ARB_CORE_SIZE           0x1100UL
#define ARB_CNFG_PHYS           0x0c40a000UL    /* which system may write through each channel */
#define ARB_CNFG_SIZE           0x1000UL
#define ARB_OBSERVER_PHYS       0x0e600000UL    /* reads: 0x80 per channel for our system (the first) */
#define ARB_OBSERVER_SIZE       0x10000UL
#define ARB_CHNLS_PHYS          0x0c600000UL    /* writes: 0x10000 per channel */
#define ARB_SYSTEM              0               /* who we are to the arbiter: the device tree's "qcom,ee" */

#define ARB_VERSION             0x000
#define ARB_VERSION_5           0x50000000u
#define ARB_VERSION_7           0x70000000u
#define ARB_FEATURES            0x004
#define ARB_CHANNEL(n)          (0x900 + 4 * (n))       /* [19:8] slave and peripheral */
#define ARB_OWNER(n)            (0x700 + 4 * (n))       /* [2:0] the system that may write through channel n */
#define ARB_MAX_CHANNELS        512

#define CHANNEL_COMMAND         0x00
#define CHANNEL_STATUS          0x08
#define CHANNEL_WDATA0          0x10
#define OBSERVER_DATA0          0x18
#define STATUS_DONE             0x1
#define STATUS_FAILURE          0x2
#define STATUS_DENIED           0x4
#define STATUS_DROPPED          0x8
#define COMMAND_WRITE           (0u << 27)      /* "extended register write long"; [11:4] register, [2:0] bytes - 1 */
#define COMMAND_READ            (1u << 27)      /* "extended register read long" */
#define TRANSFER_TIMEOUT_US     2000
#define LOCK_WAIT_US            20000           /* at the end of a restart: how long the arbiter may stay busy */
#define DROPPED                 "the transfer was dropped"

/* ---- the power-on block's register ---------------------------------------------------------------------------- */

#define PON_ID                  0x008           /* slave 0, peripheral 0x08: the PM8998's power-on block, 0x800 */
#define PON_TYPE                0x04
#define PON_TYPE_PON            0x01
#define PON_SOFT_RB_SPARE       0x8f
#define RB_MASK                 0xfe            /* bits [7:1]: the mode; bit 0 is kept */
#define RB_BOOTLOADER           (2u << 1)       /* pm8998.dtsi: mode-bootloader = <0x2> */

enum { TO_NORMAL = 0, TO_BOOTLOADER = 1 };

static struct {
	bool            ready;          /* found, ours to write, read through: a request may be kept */
	uint16_t        channel;
	uint8_t         subtype;
	vm_offset_t     core, cnfg, observer, write;
} pon;

static int reboot_to = TO_NORMAL;
static LCK_GRP_DECLARE(reboot8998_lock_group, "hakios-reboot8998");
static LCK_MTX_DECLARE(reboot8998_lock, &reboot8998_lock_group);  /* the sysctl's writers, one at a time */

static const char *
wait_done(vm_offset_t channel)
{
	uint64_t start = mach_absolute_time(), interval;
	uint32_t status;

	nanoseconds_to_absolutetime(TRANSFER_TIMEOUT_US * (uint64_t)NSEC_PER_USEC, &interval);
	do {
		status = rd(channel + CHANNEL_STATUS);
	} while (!(status & STATUS_DONE) && mach_absolute_time() - start < interval);
	return !(status & STATUS_DONE) ? "no answer from the arbiter" : (status & STATUS_DENIED) ? "the arbiter refuses" :
	       (status & STATUS_FAILURE) ? "the transfer failed" : (status & STATUS_DROPPED) ? DROPPED : NULL;
}

/* the arbiter's lock: taken (the sysctl), or tried for LOCK_WAIT_US (the end of a restart, which must not hang) */
static bool
take_lock(bool waiting)
{
	uint64_t start, interval;

	if (waiting) {
		hakios_spmi_lock();
		return true;
	}
	nanoseconds_to_absolutetime(LOCK_WAIT_US * (uint64_t)NSEC_PER_USEC, &interval);
	start = mach_absolute_time();
	do {
		if (hakios_spmi_trylock()) {
			return true;
		}
	} while (mach_absolute_time() - start < interval);
	return false;
}

/* `count' (1 to 4) registers of the power-on block from `reg' on, through our observer channel; NULL or what went wrong */
static const char *
pon_read(uint8_t reg, uint8_t *bytes, uint32_t count, bool waiting)
{
	vm_offset_t channel = pon.observer + 0x10000UL * ARB_SYSTEM + 0x80UL * pon.channel;
	const char *problem = DROPPED;
	uint32_t data = 0;

	for (int tries = 0; tries < 3 && problem != NULL && strcmp(problem, DROPPED) == 0; tries++) {
		if (!take_lock(waiting)) {
			return "the arbiter is busy";
		}
		wr(channel + CHANNEL_COMMAND, COMMAND_READ | (uint32_t)reg << 4 | (count - 1));
		problem = wait_done(channel);
		data = rd(channel + OBSERVER_DATA0);
		hakios_spmi_unlock();
	}
	if (problem != NULL) {
		return problem;
	}
	for (uint32_t i = 0; i < count; i++) {
		bytes[i] = (uint8_t)(data >> (8 * i));
	}
	return NULL;
}

/* the arbiter's channel for the power-on block still the one found (nothing else would ever be written to) */
static bool
pon_channel_still_ours(void)
{
	return ((rd(pon.core + ARB_CHANNEL(pon.channel)) >> 8) & 0xfff) == PON_ID &&
	       (rd(pon.cnfg + ARB_OWNER(pon.channel)) & 7) == ARB_SYSTEM;
}

/*
 * The arbiter mapped, the power-on block's channel that is ours found, the block read through it: 0, or the error
 * the sysctl gives. Done once, at the first request (in the requester's thread, where mapping and waiting are fine).
 */
static int
prepare(void)
{
	uint32_t version, channels;
	uint8_t type[2] = { 0, 0 }, spare = 0;
	const char *problem;
	bool found;

	if (pon.ready) {
		return 0;
	}
	if (pon.core == 0) {
		pon.core = ml_io_map(ARB_CORE_PHYS, ARB_CORE_SIZE);
		pon.cnfg = ml_io_map(ARB_CNFG_PHYS, ARB_CNFG_SIZE);
		pon.observer = ml_io_map(ARB_OBSERVER_PHYS, ARB_OBSERVER_SIZE);
	}
	version = rd(pon.core + ARB_VERSION);
	if (version < ARB_VERSION_5 || version >= ARB_VERSION_7) {
		say("reboot8998: PMIC arbiter version %#x, not 5: refused\n", version);
		return ENODEV;
	}
	channels = rd(pon.core + ARB_FEATURES) & 0x7ff;
	if (channels == 0 || channels > ARB_MAX_CHANNELS) {
		channels = ARB_MAX_CHANNELS;
	}
	found = false;
	for (uint32_t n = 0; n < channels && !found; n++) {
		uint32_t map = rd(pon.core + ARB_CHANNEL(n));

		if (map != 0 && ((map >> 8) & 0xfff) == PON_ID && (rd(pon.cnfg + ARB_OWNER(n)) & 7) == ARB_SYSTEM) {
			pon.channel = (uint16_t)n;
			found = true;
		}
	}
	if (!found) {
		say("reboot8998: no channel of the power-on block (0x800) is this system's: refused\n");
		return ENODEV;
	}
	if ((problem = pon_read(PON_TYPE, type, 2, true)) != NULL || (problem = pon_read(PON_SOFT_RB_SPARE, &spare, 1,
	    true)) != NULL) {
		say("reboot8998: reading the power-on block through channel %u: %s: refused\n", pon.channel, problem);
		return EIO;
	}
	if (type[0] != PON_TYPE_PON) {
		say("reboot8998: the block at 0x800 says type %#x, not the power-on block's (%#x): refused\n", type[0],
		    PON_TYPE_PON);
		return ENODEV;
	}
	pon.subtype = type[1];
	pon.write = ml_io_map(ARB_CHNLS_PHYS + 0x10000UL * pon.channel, 0x1000);
	os_atomic_store(&pon.ready, true, release);      /* (read at the end of the restart, perhaps on another core) */
	say("reboot8998: the power-on block (subtype %#x) through channel %u; PON_SOFT_RB_SPARE is %#04x now\n",
	    pon.subtype, pon.channel, spare);
	return 0;
}

/*
 * At the end of a restart (psci_system_power, halt_psci=1), just before SYSTEM_RESET: the one write, if root asked for
 * the boot loader. Whatever goes wrong here, nothing more is written and the restart goes on (into iOS).
 */
void
hakios_reboot_to_apply(bool reset)
{
	const char *problem = NULL;
	uint8_t now = 0, value, back = 0;

	if (!reset || os_atomic_load(&reboot_to, acquire) != TO_BOOTLOADER || !os_atomic_load(&pon.ready, acquire)) {
		return;
	}
	if (!pon_channel_still_ours()) {
		say("reboot8998: the arbiter's channel %u is no longer the power-on block's: nothing written\n", pon.channel);
		return;
	}
	if ((problem = pon_read(PON_SOFT_RB_SPARE, &now, 1, false)) != NULL) {
		say("reboot8998: reading PON_SOFT_RB_SPARE: %s: nothing written\n", problem);
		return;
	}
	value = (uint8_t)((now & ~RB_MASK) | RB_BOOTLOADER);
	problem = DROPPED;
	for (int tries = 0; tries < 3 && problem != NULL && strcmp(problem, DROPPED) == 0; tries++) {
		if (!take_lock(false)) {
			say("reboot8998: the arbiter is busy: nothing written\n");
			return;
		}
		wr(pon.write + CHANNEL_WDATA0, value);
		wr(pon.write + CHANNEL_COMMAND, COMMAND_WRITE | (uint32_t)PON_SOFT_RB_SPARE << 4);
		problem = wait_done(pon.write);
		hakios_spmi_unlock();
	}
	if (problem == NULL) {
		problem = pon_read(PON_SOFT_RB_SPARE, &back, 1, false);
	}
	if (problem != NULL) {
		say("reboot8998: PON_SOFT_RB_SPARE <- %#04x: %s\n", value, problem);
	} else {
		say("reboot8998: PON_SOFT_RB_SPARE %#04x -> %#04x (reads %#04x): %s\n", now, value, back,
		    (back & RB_MASK) == RB_BOOTLOADER ? "this restart lands in ABL's fastboot" : "NOT AS WRITTEN");
	}
}

static int
sysctl_reboot_to SYSCTL_HANDLER_ARGS
{
	char value[16];
	int error;

	strlcpy(value, os_atomic_load(&reboot_to, relaxed) == TO_BOOTLOADER ? "bootloader" : "normal", sizeof(value));
	error = sysctl_handle_string(oidp, value, sizeof(value), req);
	if (error != 0 || req->newptr == USER_ADDR_NULL) {
		return error;
	}
	if (strcmp(value, "normal") == 0) {
		os_atomic_store(&reboot_to, TO_NORMAL, relaxed);
		say("reboot8998: the next restart is left as it is (normal)\n");
		return 0;
	}
	if (strcmp(value, "bootloader") != 0 && strcmp(value, "fastboot") != 0) {
		return EINVAL;
	}
	lck_mtx_lock(&reboot8998_lock);
	error = prepare();
	if (error == 0) {
		os_atomic_store(&reboot_to, TO_BOOTLOADER, release);  /* after prepare()'s pon.ready */
		say("reboot8998: the next restart lands in ABL's fastboot (asked by pid %d)\n", proc_selfpid());
	}
	lck_mtx_unlock(&reboot8998_lock);
	return error;
}

SYSCTL_PROC(_kern_hakios, OID_AUTO, reboot_to, CTLTYPE_STRING | CTLFLAG_RW | CTLFLAG_LOCKED, NULL, 0, sysctl_reboot_to,
    "A", "where the next restart of iOS lands: normal, or bootloader (ABL's fastboot); written by root");
