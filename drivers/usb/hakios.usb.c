/*
 * The OnePlus 6T's USB port as a device (to a Mac or PC), under iOS: a USB Ethernet link to the computer (usb=2).
 *
 * The port is the SDM845's Synopsys DWC3 (0x0a600000) behind Qualcomm's wrapper ("QSCRATCH", 0x0a6f8800), with a QUSB2
 * PHY (0x088e2000), the GCC's USB30_PRIM power domain and clocks, and the apps SMMU's stream 0x740 for its DMA. Before
 * iOS it is used by ABL's fastboot and then by U-Boot's: on a run from a Mac, U-Boot's UEFI stays on core 0 and the
 * HakiOS loader keeps serving the host through it (the run's live log, "oem stop", the log at the end).
 *
 * Step 1 (usb=1) only reads, and only what is safe to read: the GCC's power-domain and clock registers always, the DWC3,
 * its wrapper and the PHY only when those say the block is powered and clocked (a read of a gated block hangs the bus),
 * the SMMU's match registers and the context they send the stream to. What a run from a Mac found (12-04, usbprobe1-2):
 * all on, the DWC3 (3.00a) in device mode and running U-Boot's fastboot at high speed, U-Boot's VBUS override and UTMI
 * clock set, and stream 0x740 sent to a context whose translation is off -- the USB's DMA goes to physical addresses.
 *
 * Step 2 (usb=2) takes the controller usb_after seconds into the boot (40 by default: the loader's live log goes on
 * until then): the loader is told first (loader_usb_claim: it stops looking at the controller, and starts it again for
 * the host once the kernel is back), then U-Boot's device is halted, not reset (the PHY, clocks and wrapper stay as
 * U-Boot set them), and the controller made a CDC-ECM device -- USB Ethernet, which macOS and Linux drive without a
 * driver -- with our event buffer, endpoint 0 and two bulk endpoints and an interrupt one. Its frames are the interface
 * ue0: 192.168.7.2/24, and 169.254.7.2/16 for a computer that gives itself a link-local address (a Mac's new USB
 * Ethernet service with no DHCP server answering: no settings to change there). One frame in each direction at a time;
 * events polled every millisecond by a thread of its own (no interrupt). The DMA memory is mapped uncached (as the
 * Wi-Fi's, hakios.lx.c), so nothing has to be cleaned or invalidated around a transfer.
 *
 * The way of doing it follows Bergamota's bring-up of the same SoC in a Poco F1 (https://github.com/ry-diffusion/bergamota,
 * MIT, bsd/dev/bergamota_usb.c of its xnu patches 0072-1037: the endpoint commands, the control transfers, the ECM
 * descriptors and notifications, the bus reset); the GCC offsets are the SDM845's (Linux gcc-sdm845.c), not the
 * SM7150's Bergamota inherited, and the 6T's device tree (sdm845-oneplus-common.dtsi) says what it is wired as:
 * peripheral only, high speed, the UTMI clock as the PIPE clock (no USB 3 PHY).
 *
 * Boot-args:
 *   usb=1          read and say what the port is left as (nothing is written)
 *   usb=2          ... and be a USB Ethernet device, ue0
 *   usb_after=<s>  when step 2 takes the controller (5 to 600; 40)
 *   usb_ecm=1      CDC-ECM instead of CDC-NCM (a Mac on macOS 26 makes no interface of ECM here: see the descriptors)
 *   usb_ncaps=<n>  NCM's bmNetworkCapabilities (1: SetEthernetPacketFilter, the default; Linux sends 0x11)
 *   usb_note=1     the speed notification before the connection one (Linux's order)
 *   usb_maxseg=<n> wMaxSegmentSize (1514 to 1600; 1518)
 *
 * kern.hakios.usb: the link's state and counters.
 */
#include <stdint.h>
#include <stdbool.h>
#include <kern/clock.h>
#include <kern/locks.h>
#include <kern/sched_prim.h>
#include <kern/startup.h>
#include <kern/thread.h>
#include <libkern/libkern.h>
#include <mach/mach_time.h>
#include <mach/mach_types.h>
#include <net/bpf.h>
#include <net/ethernet.h>
#include <net/if.h>
#include <net/if_ether.h>
#include <net/if_media.h>
#include <net/if_types.h>
#include <net/kpi_interface.h>
#include <net/kpi_protocol.h>
#include <netinet/in.h>
#include <pexpert/pexpert.h>
#include <sys/kern_event.h>
#include <sys/kpi_mbuf.h>
#include <sys/kpi_socket.h>
#include <sys/sockio.h>
#include <sys/sysctl.h>
#include <sys/systm.h>
#include <mach/vm_param.h>
#include <vm/memory_types.h>
#include <vm/vm_kern.h>

extern vm_offset_t ml_io_map(vm_offset_t phys_addr, vm_size_t size);
extern vm_offset_t ml_io_map_unmappable(vm_offset_t phys_addr, vm_size_t size, unsigned int flags);
extern uint64_t kvtophys(vm_offset_t va);
extern void loader_log_putc(char c);
extern bool loader_usb_claim(void);
SYSCTL_DECL(_kern_hakios);

static int say(const char *format, ...) __printflike(1, 2);

static int
say(const char *format, ...)
{
	char line[400];
	va_list list;

	va_start(list, format);
	vsnprintf(line, sizeof(line), format, list);
	va_end(list);
	for (const char *c = line; *c != 0; c++) {
		loader_log_putc(*c);
	}
	return printf("%s", line);
}

static uint32_t
rd(vm_offset_t base, uint32_t off)
{
	uint32_t v = *(volatile uint32_t *)(base + off);

	__asm__ volatile ("dmb oshld" ::: "memory");
	return v;
}

/* the GCC (Linux gcc-sdm845.c) */
#define GCC_PA                  0x00100000
#define GCC_SIZE                0x00090000
#define GCC_USB30_PRIM_GDSCR    0x0f004         /* bit 31: the domain is on */
#define CBCR_OFF                (1u << 31)      /* a branch's CBCR: bit 31, the clock is off */
#define RCG_CMD_ROOT_OFF        (1u << 31)

static const struct {
	const char *name;
	uint32_t off;
} cbcrs[] = {
	{ "master", 0x0f00c },                  /* 0: the controller's (gcc_usb30_prim_master_clk) */
	{ "sleep", 0x0f010 },
	{ "mock-utmi", 0x0f014 },
	{ "cfg-noc", 0x0502c },                 /* 3: the register path to it (gcc_cfg_noc_usb3_prim_axi_clk) */
	{ "aggre-axi", 0x8201c },               /* 4: its DMA path to memory */
	{ "ahb2phy", 0x6a004 },                 /* 5: the PHY's registers (gcc_usb_phy_cfg_ahb2phy_clk) */
	{ "clkref", 0x8c008 },
	{ "phy-aux", 0x0f04c },
};
#define CB_MASTER               0
#define CB_CFG_NOC              3
#define CB_AHB2PHY              5
#define GCC_MASTER_RCG          0x0f018         /* its root (gcc_usb30_prim_master_clk_src): CMD, then CFG at +4 */
#define GCC_UTMI_RCG            0x0f030

/* the controller, its wrapper and the PHY */
#define DWC3_PA                 0x0a600000
#define DWC3_SIZE               0x0000d000
#define QSCRATCH_PA             0x0a6f8800
#define QSCRATCH_SIZE           0x00000400
#define QUSB2_PA                0x088e2000
#define QUSB2_SIZE              0x00000400

/* the apps SMMU (as drivers/wifi/hakios.wifi.c reads it) */
#define SMMU_PA                 0x15000000
#define SMMU_SIZE               0x00002000
#define USB_STREAM              0x740

/* the physical address `va` (a device's address) goes to through context bank `cb`'s tables, or ~0 (reading only) */
static uint64_t
walk(uint64_t ttbr, uint32_t tcr, uint64_t va, char *how, size_t size)
{
	uint64_t table = ttbr & 0x0000fffffffff000ULL;
	unsigned t0sz = tcr & 0x3f, level = t0sz <= 24 ? 0 : 1;          /* 4 KB pages: 39 bits start at level 1 */

	for (; level <= 3; level++) {
		unsigned shift = 39 - 9 * level;
		vm_offset_t page = ml_io_map(table, 4096);
		uint64_t d;

		if (page == 0) {
			snprintf(how, size, "table %#llx not mapped", table);
			return ~0ULL;
		}
		d = *(volatile uint64_t *)(page + 8 * ((va >> shift) & 0x1ff));
		if (!(d & 1)) {
			snprintf(how, size, "level %u: invalid (%#llx)", level, d);
			return ~0ULL;
		}
		if (level == 3 || !(d & 2)) {           /* a page, or a block */
			uint64_t span = 1ULL << shift;
			snprintf(how, size, "level %u %s %#llx", level, level == 3 ? "page" : "block", d);
			return (d & 0x0000fffffffff000ULL & ~(span - 1)) | (va & (span - 1));
		}
		table = d & 0x0000fffffffff000ULL;
	}
	snprintf(how, size, "too deep");
	return ~0ULL;
}

static void
look_context(vm_offset_t s, uint32_t idr1, uint32_t cb)
{
	uint32_t page = idr1 >> 31 ? 0x10000 : 0x1000, pages = 2u << (idr1 >> 28 & 7);
	vm_offset_t gr1 = ml_io_map(SMMU_PA + page, 0x1000), c = ml_io_map(SMMU_PA + (pages + cb) * page, 0x1000);
	static const uint64_t probes[] = { 0x80000000ULL, 0xa0000000ULL, 0x100000000ULL, 0x1c0000000ULL, 0x26ced9cc0ULL, 0x27ff00000ULL };

	if (gr1 == 0 || c == 0) {
		return;
	}
	uint32_t sctlr = rd(c, 0x00), tcr = rd(c, 0x30), tcr2 = rd(c, 0x10);
	uint64_t ttbr0 = rd(c, 0x20) | (uint64_t)rd(c, 0x24) << 32;
	say("usb: SMMU context %u: CBAR %#x CBA2R %#x SCTLR %#x (%s) TCR %#x TCR2 %#x TTBR0 %#llx MAIR0 %#x FSR %#x\n", cb, rd(gr1, 4 * cb),
	    rd(gr1, 0x800 + 4 * cb), sctlr, sctlr & 1 ? "translating" : "OFF", tcr, tcr2, ttbr0, rd(c, 0x38), rd(c, 0x58));
	if (!(sctlr & 1)) {
		return;
	}
	for (unsigned i = 0; i < sizeof(probes) / sizeof(probes[0]); i++) {
		char how[80];
		uint64_t pa = walk(ttbr0, tcr, probes[i], how, sizeof(how));
		say("usb: SMMU context %u: %#llx -> %#llx (%s)%s\n", cb, probes[i], pa, how, pa == probes[i] ? " identity" : "");
	}
}

static void
look_smmu(void)
{
	vm_offset_t s = ml_io_map(SMMU_PA, SMMU_SIZE);
	uint32_t scr0, matches, covering = 0, cb = ~0u;

	if (s == 0) {
		say("usb: the SMMU could not be mapped\n");
		return;
	}
	scr0 = rd(s, 0x000);
	matches = rd(s, 0x020) & 0xff;
	for (uint32_t n = 0; n < matches && 0x800 + 4 * n < 0xc00; n++) {
		uint32_t smr = rd(s, 0x800 + 4 * n), s2cr = rd(s, 0xc00 + 4 * n);
		uint32_t wide = scr0 & 1u << 3, stream = smr & (wide ? 0xffff : 0x7fff), mask = (smr >> 16) & (wide ? 0xffff : 0x7fff);

		if (!(wide ? s2cr & 1u << 10 : smr >> 31) || ((stream ^ USB_STREAM) & ~mask) != 0) {
			continue;
		}
		say("usb: SMMU match register %u covers stream %#x: stream %#x mask %#x, s2cr %#x (type %u, context %u)\n", n,
		    USB_STREAM, stream, mask, s2cr, (s2cr >> 16) & 3, s2cr & 0xff);
		covering++;
		if (((s2cr >> 16) & 3) == 0) {
			cb = s2cr & 0xff;
		}
	}
	say("usb: SMMU scr0 %#x (%s; an unmatched stream %s); %u match registers, %u cover the USB's stream %#x\n", scr0,
	    scr0 & 1 ? "off" : "on", scr0 & 1u << 10 ? "faults" : "passes", matches, covering, USB_STREAM);
	if (cb != ~0u) {
		look_context(s, rd(s, 0x024), cb);
	}
}

static vm_offset_t usb_dwc, usb_qs;      /* the controller and its wrapper, mapped by the probe when they can be read */

/* step 1: what the boot chain left; true if the controller is powered and clocked (usb_dwc, usb_qs mapped) */
static bool
usb_probe(void)
{
	uint32_t gdsc, cb[sizeof(cbcrs) / sizeof(cbcrs[0])];
	vm_offset_t gcc, dwc, qs, phy;
	char line[300];
	size_t at = 0;

	gcc = ml_io_map(GCC_PA, GCC_SIZE);
	if (gcc == 0) {
		say("usb: the GCC could not be mapped; off\n");
		return false;
	}
	gdsc = rd(gcc, GCC_USB30_PRIM_GDSCR);
	for (unsigned i = 0; i < sizeof(cbcrs) / sizeof(cbcrs[0]); i++) {
		cb[i] = rd(gcc, cbcrs[i].off);
		at += (size_t)snprintf(line + at, sizeof(line) - at, " %s %s", cbcrs[i].name, cb[i] & CBCR_OFF ? "off" : "on");
	}
	say("usb: 1: the boot chain left the domain %s (GDSCR %#x); clocks:%s\n", gdsc & 1u << 31 ? "on" : "OFF", gdsc, line);
	say("usb: 1: master clock root CMD %#x CFG %#x (%s), mock-utmi root CMD %#x CFG %#x\n", rd(gcc, GCC_MASTER_RCG),
	    rd(gcc, GCC_MASTER_RCG + 4), rd(gcc, GCC_MASTER_RCG) & RCG_CMD_ROOT_OFF ? "off" : "on", rd(gcc, GCC_UTMI_RCG),
	    rd(gcc, GCC_UTMI_RCG + 4));
	look_smmu();
	if (!(gdsc & 1u << 31) || (cb[CB_MASTER] & CBCR_OFF) || (cb[CB_CFG_NOC] & CBCR_OFF)) {
		say("usb: 1: the controller is not powered or not clocked: its registers are not read (a later step powers it)\n");
		return false;
	}
	dwc = ml_io_map(DWC3_PA, DWC3_SIZE);
	qs = ml_io_map(QSCRATCH_PA, QSCRATCH_SIZE);
	if (dwc == 0 || qs == 0) {
		say("usb: 1: the controller could not be mapped\n");
		return false;
	}
	usb_dwc = dwc;
	usb_qs = qs;
	say("usb: 1: DWC3 GSNPSID %#x GCTL %#x GSTS %#x GUSB2PHYCFG %#x GUSB3PIPECTL %#x GUCTL %#x GUCTL1 %#x\n",
	    rd(dwc, 0xc120), rd(dwc, 0xc110), rd(dwc, 0xc118), rd(dwc, 0xc200), rd(dwc, 0xc2c0), rd(dwc, 0xc12c), rd(dwc, 0xc11c));
	say("usb: 1: DWC3 DCFG %#x DCTL %#x DEVTEN %#x DSTS %#x (speed %u, %s) DALEPENA %#x\n", rd(dwc, 0xc700), rd(dwc, 0xc704),
	    rd(dwc, 0xc708), rd(dwc, 0xc70c), rd(dwc, 0xc70c) & 7, rd(dwc, 0xc70c) & 1u << 22 ? "halted" : "RUNNING", rd(dwc, 0xc720));
	say("usb: 1: DWC3 events at %#x%08x, size %#x, count %#x; GHWPARAMS0 %#x GHWPARAMS3 %#x\n", rd(dwc, 0xc404), rd(dwc, 0xc400),
	    rd(dwc, 0xc408), rd(dwc, 0xc40c), rd(dwc, 0xc140), rd(dwc, 0xc14c));
	say("usb: 1: QSCRATCH HS_PHY_CTRL %#x GENERAL_CFG %#x SS_PHY_CTRL %#x PWR_EVNT_IRQ_STAT %#x\n", rd(qs, 0x10), rd(qs, 0x08),
	    rd(qs, 0x30), rd(qs, 0x58));
	/* the transmit FIFOs each IN endpoint is given one of (depth [15:0] in 8-byte words, start [31:16]), and the receive one */
	say("usb: 1: DWC3 TX FIFOs %#x %#x %#x %#x %#x %#x, RX FIFO %#x; GHWPARAMS6 %#x GHWPARAMS7 %#x\n", rd(dwc, 0xc300), rd(dwc, 0xc304),
	    rd(dwc, 0xc308), rd(dwc, 0xc30c), rd(dwc, 0xc310), rd(dwc, 0xc314), rd(dwc, 0xc380), rd(dwc, 0xc158), rd(dwc, 0xc15c));
	if (cb[CB_AHB2PHY] & CBCR_OFF) {
		say("usb: 1: the PHY's register clock is off: the PHY is not read\n");
		return true;
	}
	phy = ml_io_map(QUSB2_PA, QUSB2_SIZE);
	if (phy == 0) {
		return true;
	}
	/* QUSB2 v2 (Linux phy-qcom-qusb2.c, sdm845_regs_layout): one byte a word */
	say("usb: 1: QUSB2 PLL_STATUS %#x (%s) PWR_CTRL1 %#x (%s) PORT_TUNE1 %#x TEST1 %#x PLL_CORE_INPUT_OVERRIDE %#x\n",
	    rd(phy, 0x1a0) & 0xff, rd(phy, 0x1a0) & 0x20 ? "locked" : "NOT locked", rd(phy, 0x210) & 0xff,
	    rd(phy, 0x210) & 1 ? "POWERED DOWN" : "powered", rd(phy, 0x240) & 0xff, rd(phy, 0x254) & 0xff, rd(phy, 0x0a8) & 0xff);
	return true;
}

/* ---- step 2: the controller as a CDC-ECM device (USB Ethernet), ue0 ------------------------------------------------- */

/* DWC3 global and device registers (Synopsys databook as Linux drivers/usb/dwc3 uses it) */
#define GEVNTADRLO              0xc400
#define GEVNTADRHI              0xc404
#define GEVNTSIZ                0xc408
#define GEVNTCOUNT              0xc40c
#define DCFG                    0xc700
#define DCTL                    0xc704
#define DEVTEN                  0xc708
#define DSTS                    0xc70c
#define DALEPENA                0xc720
#define DEPCMDPAR2(n)           (0xc800 + 0x10 * (n))
#define DEPCMDPAR1(n)           (0xc804 + 0x10 * (n))
#define DEPCMDPAR0(n)           (0xc808 + 0x10 * (n))
#define DEPCMD(n)               (0xc80c + 0x10 * (n))
#define DCTL_RUN_STOP           (1u << 31)
#define DSTS_DEVCTRLHLT         (1u << 22)
#define DEPCMD_SETEPCONFIG      1
#define DEPCMD_SETTRANSFRESOURCE 2
#define DEPCMD_SETSTALL         4
#define DEPCMD_CLEARSTALL       5
#define DEPCMD_STARTTRANSFER    6
#define DEPCMD_ENDTRANSFER      8
#define DEPCMD_DEPSTARTCFG      9
#define DEPCMD_CMDACT           (1u << 10)
#define DEPCMD_FORCERM          (1u << 11)
#define TRB_HWO                 (1u << 0)
#define TRB_LST                 (1u << 1)
#define TRB_ISP_IMI             (1u << 10)
#define TRB_IOC                 (1u << 11)
#define TRBCTL_NORMAL           (1u << 4)
#define TRBCTL_SETUP            (2u << 4)
#define TRBCTL_STATUS2          (3u << 4)
#define TRBCTL_STATUS3          (4u << 4)
#define TRBCTL_DATA             (5u << 4)
/* the wrapper: VBUS seen as valid without the charger's say (Linux dwc3_qcom_vbus_override_enable) */
#define QS_HS_PHY_CTRL          0x10
#define QS_UTMI_OTG_VBUS_VALID  (1u << 20)
#define QS_SW_SESSVLD_SEL       (1u << 28)
#define QS_SS_PHY_CTRL          0x30
#define QS_LANE0_PWR_PRESENT    (1u << 24)

/* the DMA memory: one piece, mapped uncached */
#define UD_EVT                  0x0000          /* the event buffer */
#define UD_EVT_SIZE             0x1000
#define UD_TRB_OUT              0x1000          /* ep0 OUT */
#define UD_TRB_IN               0x1010          /* ep0 IN */
#define UD_TRB_RX               0x1020          /* bulk OUT: computer -> phone */
#define UD_TRB_TX               0x1030          /* bulk IN: phone -> computer */
#define UD_SETUP                0x1040          /* the 8 bytes of a SETUP */
#define UD_TRB_INT              0x1050          /* interrupt IN: notifications */
#define UD_DATA                 0x1100          /* ep0's data stage */
#define UD_NOTIFY               0x1300
#define UD_RX                   0x2000          /* one transfer in: a frame (ECM) or a transfer block of frames (NCM) */
#define UD_RX_MAX               0x4000          /* NCM's dwNtbOutMaxSize; a multiple of 512 */
#define UD_TX                   0x6000          /* one transfer out: a frame, or a block with one frame in it */
#define UD_TX_MAX               0x800
#define UD_FRAME_MAX            0x800
#define UD_SIZE                 0x8000
/* NCM's 16-bit transfer blocks (CDC NCM 1.0; Linux f_ncm.c): a header, a table of the frames, the frames */
#define NTH16_SIG               0x484d434eu     /* "NCMH" */
#define NDP16_SIG               0x304d434eu     /* "NCM0" (no CRC) */
#define NCM_TX_DGRAM_AT         28              /* the header (12), a table of one frame and its end (16): 4-aligned */
/* physical endpoints: 2n OUT, 2n + 1 IN */
#define EP_RX                   2               /* 0x01 bulk OUT */
#define EP_TX                   3               /* 0x81 bulk IN */
#define EP_INT                  5               /* 0x82 interrupt IN */
#define UD_TXQ                  32

/*
 * The descriptors: a composite device (EF/02/01) with an interface association around the pair of interfaces.
 * CDC-NCM by default: a Mac on macOS 26 has two drivers for ECM, its kernel's and a DriverKit one, and on this device
 * they split it (12-04, usbnet6: the DriverKit control driver left after 17 ms, the kernel's took the control interface,
 * the DriverKit data driver the data one, and no interface came of it); for NCM there is only the kernel's, as there is in
 * Windows 10 and later (UsbNcm) and Linux (cdc_ncm). CDC-ECM, Bergamota's choice, with usb_ecm=1.
 * What a Mac's driver (AppleUSBNCM 5.0, macOS 26.6) wants before its interface runs: after its enable, IONetworkInterface
 * sets the packet filter and the multicast list, and the driver turns down the first without SetEthernetPacketFilter in
 * bmNetworkCapabilities and the second when the list is longer than wNumberMCFilters (IPv6 joins groups at once), each
 * kIOReturnUnsupported, and the interface is disabled again: UP, never RUNNING (12-04, usbnet8-15, from the driver's code).
 * VID 0x1209 / PID 0x0001: pid.codes' test ID, for development only.
 */
static const uint8_t ud_dev_desc[18] = {
	18, 1, 0x00, 0x02, 0xef, 0x02, 0x01, 64,
	0x09, 0x12, 0x01, 0x00, 0x00, 0x01, 1, 2, 3, 1,
};
static uint8_t ud_cfg_desc[] = {                             /* not const: usb_maxseg= */
	9, 2, 88, 0, 2, 1, 0, 0x80, 250,                        /* configuration: 2 interfaces, 500 mA */
	8, 0x0b, 0, 2, 0x02, 0x06, 0x00, 0,                     /* association: interfaces 0-1, CDC ECM */
	9, 4, 0, 0, 1, 0x02, 0x06, 0x00, 0,                     /* interface 0: communication, ECM, 1 endpoint */
	5, 0x24, 0x00, 0x10, 0x01,                              /* header: CDC 1.10 */
	5, 0x24, 0x06, 0, 1,                                    /* union: control 0, data 1 */
	13, 0x24, 0x0f, 4, 0, 0, 0, 0, 0xee, 0x05, 32, 0, 0,    /* Ethernet: the address in string 4, segments of 1518, 32 multicast filters */
	7, 5, 0x82, 0x03, 16, 0, 4,                             /* 0x82 interrupt IN, 16 bytes, every 1 ms */
	9, 4, 1, 0, 0, 0x0a, 0x00, 0x00, 0,                     /* interface 1, setting 0: data, no endpoints */
	9, 4, 1, 1, 2, 0x0a, 0x00, 0x00, 0,                     /* interface 1, setting 1: two bulk endpoints */
	7, 5, 0x81, 0x02, 0x00, 0x02, 0,                        /* 0x81 bulk IN, 512 */
	7, 5, 0x01, 0x02, 0x00, 0x02, 0,                        /* 0x01 bulk OUT, 512 */
};
static uint8_t ud_ncm_cfg_desc[] = {                         /* not const: usb_ncaps=, usb_maxseg= */
	9, 2, 94, 0, 2, 1, 0, 0x80, 250,                        /* configuration: 2 interfaces, 500 mA */
	8, 0x0b, 0, 2, 0x02, 0x0d, 0x00, 0,                     /* association: interfaces 0-1, CDC NCM */
	9, 4, 0, 0, 1, 0x02, 0x0d, 0x00, 0,                     /* interface 0: communication, NCM, 1 endpoint */
	5, 0x24, 0x00, 0x10, 0x01,                              /* header: CDC 1.10 */
	5, 0x24, 0x06, 0, 1,                                    /* union: control 0, data 1 */
	13, 0x24, 0x0f, 4, 0, 0, 0, 0, 0xee, 0x05, 32, 0, 0,    /* Ethernet: the address in string 4, segments of 1518, 32 multicast filters */
	6, 0x24, 0x1a, 0x00, 0x01, 0x01,                        /* NCM 1.0; bmNetworkCapabilities (byte 54): SetEthernetPacketFilter */
	7, 5, 0x82, 0x03, 16, 0, 4,                             /* 0x82 interrupt IN, 16 bytes, every 1 ms */
	9, 4, 1, 0, 0, 0x0a, 0x00, 0x01, 0,                     /* interface 1, setting 0: data (NTB), no endpoints */
	9, 4, 1, 1, 2, 0x0a, 0x00, 0x01, 0,                     /* interface 1, setting 1: two bulk endpoints */
	7, 5, 0x81, 0x02, 0x00, 0x02, 0,                        /* 0x81 bulk IN, 512 */
	7, 5, 0x01, 0x02, 0x00, 0x02, 0,                        /* 0x01 bulk OUT, 512 */
};
/*
 * The sizes, as wTotalLength says them: with the arrays sized by hand at 80 and 86 the last 8 bytes of each were dropped
 * without a word, the bulk OUT endpoint's descriptor and the last byte of the IN one, and a Mac found no OUT endpoint
 * ("setupDataTransfers: ... OUT EP 0xff", enable 0xe00002bd: 12-04, usbnet19, in its kernel log).
 */
_Static_assert(sizeof(ud_cfg_desc) == 88, "ud_cfg_desc: wTotalLength");
_Static_assert(sizeof(ud_ncm_cfg_desc) == 94, "ud_ncm_cfg_desc: wTotalLength");

/*
 * GET_NTB_PARAMETERS: 16-bit blocks only, 16 KB each way, frames 4-aligned, up to 32 frames in a block from the computer
 * (wNtbOutMaxDatagrams: 0 is "no limit" in the spec and in Linux, but a Mac's driver made its own maximum of it 0 --
 * DatagramOutputCountCalculatedMax -- and never brought the link up: 12-04, usbnet11-12)
 */
static const uint8_t ud_ntb_params[28] = {
	28, 0, 0x01, 0x00,                                      /* wLength, bmNtbFormatsSupported: NTB16 */
	0x00, 0x40, 0, 0, 4, 0, 0, 0, 4, 0, 0, 0,               /* dwNtbInMaxSize 16384, IN divisor 4, remainder 0, alignment 4 */
	0x00, 0x40, 0, 0, 4, 0, 0, 0, 4, 0, 32, 0,              /* dwNtbOutMaxSize 16384, OUT divisor 4, remainder 0, alignment 4,
	                                                         * wNtbOutMaxDatagrams 32 */
};
/* string 4: the computer's own address on the link (the Ethernet descriptor's iMACAddress); the phone's is ...:02 */
static const char *const ud_strings[] = { NULL, "HakiOS", "OnePlus 6T (HakiOS USB Ethernet)", "fajita", "02484B000001" };
static const uint8_t ud_phone_mac[ETHER_ADDR_LEN] = { 0x02, 0x48, 0x4b, 0x00, 0x00, 0x02 };

static struct {
	vm_offset_t dwc, qs, dma;
	uint64_t dma_pa;
	uint32_t evt_pos;
	enum { EP0_SETUP, EP0_DATA, EP0_WAIT_STATUS2, EP0_WAIT_STATUS3, EP0_STATUS } state;
	bool configured, running, ncm;
	uint8_t data_alt, notify_stage;
	uint32_t notes_read, tx_asks, dhcp_answers;
	bool speed_due, link_due;               /* notifications still to send, one at a time (Linux f_ncm's ncm_notify) */
	uint16_t ntb_seq;
	bool xfer_active[6];
	uint8_t xfer_res[6];
	ifnet_t ifp;
	mbuf_t txq[UD_TXQ];
	unsigned txq_head, txq_count;
	bool tx_busy;
	uint64_t rx_frames, tx_frames, tx_dropped;
	uint32_t rx_bad, alt_changes;
	uint32_t events, setups, resets, connects, cmd_fails;
	int sleep_chan;
} ud;
static uint32_t ud_after_s = 40;
static uint32_t ud_note_speed_first;            /* usb_note=1: CONNECTION_SPEED_CHANGE before NETWORK_CONNECTION (Linux) */

/* microseconds since boot, for the order of things on the bus */
static uint32_t
ud_us(void)
{
	uint64_t ns;

	absolutetime_to_nanoseconds(mach_absolute_time(), &ns);
	return (uint32_t)(ns / 1000);
}
static LCK_GRP_DECLARE(ud_lck_grp, "hakios-usb");
static LCK_MTX_DECLARE(ud_lock, &ud_lck_grp);       /* the queue of frames out and the bulk IN endpoint */

static inline void
dwc_wr(uint32_t off, uint32_t v)
{
	*(volatile uint32_t *)(ud.dwc + off) = v;
	__asm__ volatile ("dsb sy" ::: "memory");
}

static inline uint32_t
dwc_rd(uint32_t off)
{
	return rd(ud.dwc, off);
}

static void
ud_sleep_ms(unsigned ms)
{
	uint64_t deadline;

	clock_interval_to_deadline(ms, NSEC_PER_MSEC, &deadline);
	(void)assert_wait_deadline(&ud.sleep_chan, THREAD_UNINT, deadline);
	(void)thread_block(THREAD_CONTINUE_NULL);
}

static int
ud_epcmd(unsigned ep, uint32_t cmd, uint32_t p0, uint32_t p1, uint32_t p2)
{
	dwc_wr(DEPCMDPAR0(ep), p0);
	dwc_wr(DEPCMDPAR1(ep), p1);
	dwc_wr(DEPCMDPAR2(ep), p2);
	dwc_wr(DEPCMD(ep), cmd | DEPCMD_CMDACT);
	for (int i = 0; i < 1000; i++) {
		uint32_t v = dwc_rd(DEPCMD(ep));

		if (!(v & DEPCMD_CMDACT)) {
			if ((v >> 12) & 0xf) {
				ud.cmd_fails++;
				say("usb: 2: endpoint %u command %#x: status %u\n", ep, cmd & 0xf, (v >> 12) & 0xf);
				return -1;
			}
			return 0;
		}
		delay(1);
	}
	ud.cmd_fails++;
	say("usb: 2: endpoint %u command %#x: no answer\n", ep, cmd & 0xf);
	return -1;
}

/* one TRB at `trb` for buffer `buf` (offsets in the DMA memory) on physical endpoint `ep` */
static void
ud_start_trb(unsigned ep, uint32_t trb, uint32_t buf, uint32_t len, uint32_t ctl)
{
	volatile uint32_t *t = (volatile uint32_t *)(ud.dma + trb);
	uint64_t bpa = ud.dma_pa + buf, tpa = ud.dma_pa + trb;

	t[0] = (uint32_t)bpa;
	t[1] = (uint32_t)(bpa >> 32);
	t[2] = len;
	t[3] = ctl | TRB_HWO | TRB_LST | TRB_ISP_IMI | TRB_IOC;
	__asm__ volatile ("dsb sy" ::: "memory");
	if (ud_epcmd(ep, DEPCMD_STARTTRANSFER, (uint32_t)(tpa >> 32), (uint32_t)tpa, 0) == 0) {
		ud.xfer_res[ep] = (uint8_t)((dwc_rd(DEPCMD(ep)) >> 16) & 0x7f);
		ud.xfer_active[ep] = true;
	}
}

static void
ud_start(unsigned ep, uint32_t buf, uint32_t len, uint32_t ctl)
{
	ud_start_trb(ep, ep ? UD_TRB_IN : UD_TRB_OUT, buf, len, ctl);
}

static void
ud_start_setup(void)
{
	ud.state = EP0_SETUP;
	ud_start(0, UD_SETUP, 8, TRBCTL_SETUP);
}

static void
ud_stall(void)
{
	ud_epcmd(0, DEPCMD_SETSTALL, 0, 0, 0);
	ud_start_setup();
}

static uint32_t
ud_string(unsigned idx, uint8_t *out)
{
	const char *str;
	uint32_t n = 2;

	if (idx == 0) {
		out[0] = 4; out[1] = 3; out[2] = 0x09; out[3] = 0x04;   /* English (US) */
		return 4;
	}
	if (idx >= sizeof(ud_strings) / sizeof(ud_strings[0])) {
		return 0;
	}
	for (str = ud_strings[idx]; *str && n < 126; str++) {
		out[n++] = (uint8_t)*str;
		out[n++] = 0;
	}
	out[0] = (uint8_t)n;
	out[1] = 3;
	return n;
}

static void ud_rx_arm(void);
static void ud_tx_kick_locked(void);

/* the link's state to whoever listens for kernel events (as drivers/net/hakios.net.c tells it) */
static void
ud_link_event(bool up)
{
	_Alignas(struct kern_event_msg) char message[sizeof(struct kern_event_msg) + sizeof(struct net_event_data)] = { 0 };
	struct kern_event_msg *header = (struct kern_event_msg *)message;
	struct net_event_data *about = (struct net_event_data *)(header + 1);

	if (ud.ifp == NULL) {
		return;
	}
	header->total_size = sizeof(message);
	header->vendor_code = KEV_VENDOR_APPLE;
	header->kev_class = KEV_NETWORK_CLASS;
	header->kev_subclass = KEV_DL_SUBCLASS;
	header->event_code = up ? KEV_DL_LINK_ON : KEV_DL_LINK_OFF;
	about->if_family = ifnet_family(ud.ifp);
	about->if_unit = ifnet_unit(ud.ifp);
	strlcpy(about->if_name, ifnet_name(ud.ifp), IFNAMSIZ);
	ifnet_event(ud.ifp, header);
}

/*
 * The notifications on the interrupt endpoint, one at a time (a second StartTransfer while one is out is refused: 12-04,
 * usbnet7): NETWORK_CONNECTION (connected), then CONNECTION_SPEED_CHANGE (usb_note=1: the other way, as Linux f_ncm
 * sends them; a Mac read only the first, the speed, in each of its 25 ms tries: usbnet13-14), when the computer
 * configures us and again each time it turns the data interface on, on an endpoint it reads every millisecond (a Mac turned the data interface
 * on and off four times in 25 ms and left it off, with the notifications read every 32 ms: 12-04, usbnet8-10). The next
 * goes out when the last is through (ud_event).
 */
static void
ud_notify_kick(void)
{
	uint8_t *n = (uint8_t *)(ud.dma + UD_NOTIFY);

	if (!ud.configured || ud.xfer_active[EP_INT]) {
		return;
	}
	if (ud.speed_due && (ud_note_speed_first || !ud.link_due)) {
		const uint32_t rate = 13u * 512u * 8u * 1000u * 8u;

		ud.speed_due = false;
		n[0] = 0xa1; n[1] = 0x2a; n[2] = 0; n[3] = 0; n[4] = 0; n[5] = 0; n[6] = 8; n[7] = 0;
		for (int i = 0; i < 4; i++) {
			n[8 + i] = (uint8_t)(rate >> (8 * i));
			n[12 + i] = (uint8_t)(rate >> (8 * i));
		}
		ud_start_trb(EP_INT, UD_TRB_INT, UD_NOTIFY, 16, TRBCTL_NORMAL);
	} else if (ud.link_due) {
		/* connected for as long as the computer has us configured: ue0 is up on this side whatever the data setting */
		ud.link_due = false;
		n[0] = 0xa1; n[1] = 0x00; n[2] = 1; n[3] = 0; n[4] = 0; n[5] = 0; n[6] = 0; n[7] = 0;
		ud_start_trb(EP_INT, UD_TRB_INT, UD_NOTIFY, 8, TRBCTL_NORMAL);
	}
}

/* end what a data endpoint has going, and its sequence back to DATA0 (a change of the setting, a reset) */
static void
ud_data_ep_stop(unsigned ep)
{
	if (ud.xfer_active[ep]) {
		ud_epcmd(ep, DEPCMD_ENDTRANSFER | DEPCMD_FORCERM | ((uint32_t)ud.xfer_res[ep] << 16), 0, 0, 0);
		ud.xfer_active[ep] = false;
		delay(200);
	}
	ud_epcmd(ep, DEPCMD_CLEARSTALL, 0, 0, 0);
}

/* SET_CONFIGURATION(1): the bulk endpoints and the interrupt one */
static void
ud_configure(void)
{
	if (ud.configured) {
		return;
	}
	if (ud_epcmd(0, DEPCMD_DEPSTARTCFG | (2u << 16), 0, 0, 0) ||
	    ud_epcmd(EP_RX, DEPCMD_SETEPCONFIG, (2u << 1) | (512u << 3), (1u << 8) | ((uint32_t)EP_RX << 25), 0) ||
	    ud_epcmd(EP_RX, DEPCMD_SETTRANSFRESOURCE, 1, 0, 0) ||
	    ud_epcmd(EP_TX, DEPCMD_SETEPCONFIG, (2u << 1) | (512u << 3) | (1u << 17), (1u << 8) | (1u << 10) | ((uint32_t)EP_TX << 25), 0) ||
	    ud_epcmd(EP_TX, DEPCMD_SETTRANSFRESOURCE, 1, 0, 0) ||
	    ud_epcmd(EP_INT, DEPCMD_SETEPCONFIG, (3u << 1) | (16u << 3) | (2u << 17), (1u << 8) | (3u << 16) | ((uint32_t)EP_INT << 25), 0) ||
	    ud_epcmd(EP_INT, DEPCMD_SETTRANSFRESOURCE, 1, 0, 0)) {
		say("usb: 2: the data endpoints could not be set up\n");
		return;
	}
	dwc_wr(DALEPENA, dwc_rd(DALEPENA) | (1u << EP_RX) | (1u << EP_TX) | (1u << EP_INT));
	ud.configured = true;
	ud_rx_arm();
	ud.speed_due = ud.link_due = true;              /* the link's state from the start, before any change of setting */
	ud_notify_kick();
	say("usb: 2: configured by the computer: the data endpoints are set up (DALEPENA %#x, receive %s)\n", dwc_rd(DALEPENA),
	    ud.xfer_active[EP_RX] ? "armed" : "NOT ARMED");
}

static void
ud_setup(void)
{
	const uint8_t *st = (const uint8_t *)(ud.dma + UD_SETUP);
	uint8_t *data = (uint8_t *)(ud.dma + UD_DATA);
	uint8_t type = st[0], req = st[1];
	uint16_t value = (uint16_t)(st[2] | st[3] << 8), index = (uint16_t)(st[4] | st[5] << 8), length = (uint16_t)(st[6] | st[7] << 8);
	uint32_t n = 0;
	bool ok = true, data_in = (type & 0x80) != 0;

	if (ud.setups++ < 60) {
		say("usb: 2: setup %02x %02x %04x %04x %u at %u us\n", type, req, value, index, length, ud_us());
	}
	if ((type & 0x60) == 0x20 && ud.ncm && (type & 0x80)) {        /* NCM's GET requests */
		if (req == 0x80) {                      /* GET_NTB_PARAMETERS */
			memcpy(data, ud_ntb_params, sizeof(ud_ntb_params)); n = sizeof(ud_ntb_params);
		} else if (req == 0x83) {               /* GET_NTB_FORMAT: 16-bit */
			data[0] = 0; data[1] = 0; n = 2;
		} else if (req == 0x85) {               /* GET_NTB_INPUT_SIZE */
			data[0] = 0x00; data[1] = 0x40; data[2] = 0; data[3] = 0; n = 4;
		} else if (req == 0x87) {               /* GET_MAX_DATAGRAM_SIZE: wMaxSegmentSize */
			data[0] = ud_ncm_cfg_desc[44]; data[1] = ud_ncm_cfg_desc[45]; n = 2;
		} else if (req == 0x89) {               /* GET_CRC_MODE: none */
			data[0] = 0; data[1] = 0; n = 2;
		} else {
			ok = false;
		}
	} else if ((type & 0x60) == 0x20) {     /* SET_ETHERNET_PACKET_FILTER, NCM's SET_NTB_FORMAT, _INPUT_SIZE, ...: taken */
		ok = true;
	} else if ((type & 0x60) != 0) {
		ok = false;
	} else if (req == 6) {                  /* GET_DESCRIPTOR */
		switch (value >> 8) {
		case 1: memcpy(data, ud_dev_desc, sizeof(ud_dev_desc)); n = sizeof(ud_dev_desc); break;
		case 2:
			if (ud.ncm) {
				memcpy(data, ud_ncm_cfg_desc, sizeof(ud_ncm_cfg_desc)); n = sizeof(ud_ncm_cfg_desc);
			} else {
				memcpy(data, ud_cfg_desc, sizeof(ud_cfg_desc)); n = sizeof(ud_cfg_desc);
			}
			break;
		case 3: n = ud_string(value & 0xff, data); ok = n != 0; break;
		default: ok = false; break;
		}
	} else if (req == 5) {                  /* SET_ADDRESS (the controller keeps to the timing) */
		dwc_wr(DCFG, (dwc_rd(DCFG) & ~(0x7fu << 3)) | ((uint32_t)(value & 0x7f) << 3));
		say("usb: 2: address %u\n", value & 0x7f);
	} else if (req == 9) {                  /* SET_CONFIGURATION */
		if (value == 1) {
			ud_configure();
		}
	} else if (req == 8) {                  /* GET_CONFIGURATION */
		data[0] = ud.configured ? 1 : 0; n = 1;
	} else if (req == 0) {                  /* GET_STATUS */
		data[0] = 0; data[1] = 0; n = 2;
	} else if (req == 11) {                 /* SET_INTERFACE */
		if (index == 1 && ud.configured) {
			bool was = ud.data_alt == 1;

			/* a new setting starts the data endpoints over (Linux disables and enables them) */
			lck_mtx_lock(&ud_lock);
			ud_data_ep_stop(EP_RX);
			ud_data_ep_stop(EP_TX);
			ud.tx_busy = false;
			ud.data_alt = (uint8_t)value;
			lck_mtx_unlock(&ud_lock);
			if (value == 1) {
				ud_rx_arm();
				/* the speed and the link again, as soon as the data interface is on (a Mac gives up within 25 ms) */
				ud.speed_due = ud.link_due = true;
				ud_notify_kick();
			}
			if ((value == 1) != was) {
				ud_link_event(value == 1);
			}
			if (ud.alt_changes++ < 12) {
				say("usb: 2: the computer has turned the data interface %s\n", value == 1 ? "on: ue0's link is up" : "off");
			}
		}
	} else if (req == 10) {                 /* GET_INTERFACE */
		data[0] = index == 1 ? ud.data_alt : 0; n = 1;
	} else if (req == 1 || req == 3) {      /* CLEAR_FEATURE, SET_FEATURE */
	} else {
		ok = false;
	}
	if (!ok) {
		ud_stall();
		return;
	}
	if (length == 0) {
		ud.state = EP0_WAIT_STATUS2;    /* the status stage on XferNotReady */
		return;
	}
	ud.state = EP0_DATA;
	if (data_in) {
		ud_start(1, UD_DATA, n < length ? n : length, TRBCTL_DATA);
	} else if (length <= UD_NOTIFY - UD_DATA) {
		/* a multiple of the 64-byte packets, all of it (SET_ETHERNET_MULTICAST_FILTERS: 6 bytes an address) */
		ud_start(0, UD_DATA, (length + 63u) & ~63u, TRBCTL_DATA);
	} else {
		ud_stall();
	}
}

/* ---- ue0 ---- */

static void
ud_rx_arm(void)
{
	ud_start_trb(EP_RX, UD_TRB_RX, UD_RX, ud.ncm ? UD_RX_MAX : UD_FRAME_MAX, TRBCTL_NORMAL);
}

/*
 * A DHCP server of one lease on the link: the computer's DHCP client asks as soon as the link is up (a Mac does on its
 * network service for the device) and gets 192.168.7.1/24, the phone being 192.168.7.2. No router and no DNS in it: the
 * computer keeps its own way out (a Mac would otherwise put the link above its Wi-Fi). Link-local (169.254) alone was not
 * enough: ARP went through but the phone never answered a ping from the Mac's own 169.254 address (12-04, usbnet21).
 */
#define UD_DHCP_CLIENT          0xc0a80701u     /* 192.168.7.1 */
#define UD_DHCP_SERVER          0xc0a80702u     /* 192.168.7.2: ue0's address */

static errno_t ud_if_output(ifnet_t ifp, mbuf_t m);

static inline void
put32(uint8_t *p, uint32_t v)
{
	p[0] = (uint8_t)(v >> 24); p[1] = (uint8_t)(v >> 16); p[2] = (uint8_t)(v >> 8); p[3] = (uint8_t)v;
}

/* the frame at `at` is a DHCP request from the computer: answer it (OFFER to DISCOVER, ACK or NAK to REQUEST) */
static bool
ud_dhcp(uint32_t at, uint32_t len)
{
	const uint8_t *p = (const uint8_t *)(ud.dma + at);
	uint32_t ihl, u, o, sum = 0;
	uint8_t type = 0, reply;
	bool want_other = false;
	mbuf_t m = NULL;
	uint8_t *r;

	if (len < 14 + 20 + 8 + 240 || p[12] != 0x08 || p[13] != 0x00 || (p[14] >> 4) != 4) {
		return false;
	}
	ihl = (uint32_t)(p[14] & 0xf) * 4;
	u = 14 + ihl;
	if (p[14 + 9] != 17 || u + 8 + 240 > len || p[u] != 0 || p[u + 1] != 68 || p[u + 2] != 0 || p[u + 3] != 67) {
		return false;
	}
	u += 8;                                 /* the BOOTP message */
	if (p[u] != 1 || p[u + 1] != 1 || p[u + 2] != 6 || p[u + 236] != 99 || p[u + 237] != 130 || p[u + 238] != 83 ||
	    p[u + 239] != 99) {
		return false;
	}
	for (o = u + 240; o < len && p[o] != 255;) {
		if (p[o] == 0) {
			o++;
			continue;
		}
		if (o + 2 > len || o + 2 + p[o + 1] > len) {
			break;
		}
		if (p[o] == 53 && p[o + 1] == 1) {
			type = p[o + 2];
		} else if (p[o] == 50 && p[o + 1] == 4) {       /* the address it asks for */
			want_other = ((uint32_t)p[o + 2] << 24 | (uint32_t)p[o + 3] << 16 | (uint32_t)p[o + 4] << 8 | p[o + 5]) !=
			    UD_DHCP_CLIENT;
		}
		o += 2 + p[o + 1];
	}
	if (type == 1) {
		reply = 2;                      /* DISCOVER -> OFFER */
	} else if (type == 3) {
		reply = want_other ? 6 : 5;     /* REQUEST -> ACK, or NAK for an address of another network */
	} else {
		return type != 0;               /* RELEASE, DECLINE, INFORM: nothing to say */
	}
	if (mbuf_gethdr(MBUF_DONTWAIT, MBUF_TYPE_DATA, &m) != 0 || mbuf_mclget(MBUF_DONTWAIT, MBUF_TYPE_DATA, &m) != 0 ||
	    !(mbuf_flags(m) & MBUF_EXT)) {
		if (m != NULL) {
			mbuf_freem(m);
		}
		return true;
	}
	r = (uint8_t *)mbuf_data(m);
	memset(r, 0, 14 + 20 + 8 + 300);
	memset(r, 0xff, 6);                     /* to everyone: the client has no address yet */
	memcpy(r + 6, ud_phone_mac, 6);
	r[12] = 0x08;
	r[14] = 0x45; r[16] = 0x01; r[17] = 0x48; r[22] = 64; r[23] = 17;      /* 328 bytes, TTL 64, UDP */
	put32(r + 26, UD_DHCP_SERVER);
	put32(r + 30, 0xffffffffu);
	for (int i = 14; i < 34; i += 2) {
		sum += (uint32_t)r[i] << 8 | r[i + 1];
	}
	sum = (sum & 0xffff) + (sum >> 16);
	sum = (sum & 0xffff) + (sum >> 16);
	r[24] = (uint8_t)(~sum >> 8); r[25] = (uint8_t)~sum;
	r[35] = 67; r[37] = 68; r[38] = 0x01; r[39] = 0x34;                    /* ports 67 -> 68, 308 bytes, no checksum */
	uint8_t *b = r + 42;
	b[0] = 2; b[1] = 1; b[2] = 6;
	memcpy(b + 4, p + u + 4, 4);            /* xid */
	memcpy(b + 10, p + u + 10, 2);          /* flags */
	if (reply != 6) {
		put32(b + 16, UD_DHCP_CLIENT);
	}
	memcpy(b + 28, p + u + 28, 16);         /* chaddr */
	b[236] = 99; b[237] = 130; b[238] = 83; b[239] = 99;
	o = 240;
	b[o++] = 53; b[o++] = 1; b[o++] = reply;
	b[o++] = 54; b[o++] = 4; put32(b + o, UD_DHCP_SERVER); o += 4;
	if (reply != 6) {
		b[o++] = 51; b[o++] = 4; put32(b + o, 86400); o += 4;           /* a day */
		b[o++] = 1; b[o++] = 4; put32(b + o, 0xffffff00u); o += 4;      /* /24 */
	}
	b[o] = 255;
	mbuf_setlen(m, 14 + 20 + 8 + 300);
	mbuf_pkthdr_setlen(m, 14 + 20 + 8 + 300);
	if (ud.dhcp_answers++ < 8) {
		say("usb: 2: DHCP %s from the computer: %s\n", type == 1 ? "DISCOVER" : "REQUEST",
		    reply == 2 ? "offered 192.168.7.1" : reply == 5 ? "192.168.7.1 is its address" : "NAK (it asked for another)");
	}
	ud_if_output(ud.ifp, m);
	return true;
}

/* one Ethernet frame that has arrived, at `at` in the DMA memory, to ue0 */
static void
ud_rx_frame(uint32_t at, uint32_t len)
{
	mbuf_t m = NULL;

	if (ud.ifp != NULL && ud_dhcp(at, len)) {
		return;
	}
	if (ud.ifp != NULL && len >= ETHER_HDR_LEN && len <= ETHER_MAX_LEN &&
	    mbuf_gethdr(MBUF_DONTWAIT, MBUF_TYPE_DATA, &m) == 0 && mbuf_mclget(MBUF_DONTWAIT, MBUF_TYPE_DATA, &m) == 0 &&
	    (mbuf_flags(m) & MBUF_EXT) && mbuf_maxlen(m) >= len) {
		struct ifnet_stat_increment_param stats = {};

		memcpy(mbuf_data(m), (const void *)(ud.dma + at), len);
		mbuf_setlen(m, len);
		mbuf_pkthdr_setlen(m, len);
		mbuf_pkthdr_setrcvif(m, ud.ifp);
		mbuf_pkthdr_setheader(m, mbuf_data(m));
		mbuf_pkthdr_adjustlen(m, -ETHER_HDR_LEN);
		(void)mbuf_setdata(m, (char *)mbuf_data(m) + ETHER_HDR_LEN, mbuf_len(m) - ETHER_HDR_LEN);
		stats.packets_in = 1;
		stats.bytes_in = len;
		ud.rx_frames++;
		ifnet_input(ud.ifp, m, &stats);
	} else if (m != NULL) {
		mbuf_freem(m);
	}
}

static inline uint16_t
le16_at(uint32_t at)
{
	const volatile uint8_t *p = (const volatile uint8_t *)(ud.dma + at);
	return (uint16_t)(p[0] | p[1] << 8);
}

static inline uint32_t
le32_at(uint32_t at)
{
	return (uint32_t)le16_at(at) | (uint32_t)le16_at(at + 2) << 16;
}

static void
ud_rx_done(void)
{
	volatile uint32_t *t = (volatile uint32_t *)(ud.dma + UD_TRB_RX);
	uint32_t len = (ud.ncm ? UD_RX_MAX : UD_FRAME_MAX) - (t[2] & 0xffffff);

	if (!ud.ncm) {
		ud_rx_frame(UD_RX, len);
	} else if (len >= 12 + 16 && le32_at(UD_RX) == NTH16_SIG) {
		/* the block's header, then each table of frames (wNdpIndex, and each table's wNextNdpIndex), its frames to ue0 */
		uint32_t ndp = le16_at(UD_RX + 10), tables = 0;

		while (ndp != 0 && ndp + 12 <= len && tables++ < 8) {
			uint32_t sig = le32_at(UD_RX + ndp), tlen = le16_at(UD_RX + ndp + 4);

			if (sig != NDP16_SIG || tlen < 16 || ndp + tlen > len) {
				break;
			}
			for (uint32_t e = ndp + 8; e + 4 <= ndp + tlen; e += 4) {
				uint32_t at = le16_at(UD_RX + e), flen = le16_at(UD_RX + e + 2);

				if (at == 0 || flen == 0) {
					break;
				}
				if (at + flen <= len) {
					ud_rx_frame(UD_RX + at, flen);
				}
			}
			ndp = le16_at(UD_RX + ndp + 6);
		}
	} else if (ud.rx_bad++ < 10) {
		say("usb: 2: a transfer of %u bytes that is no NCM block (%#x)\n", len, len >= 4 ? le32_at(UD_RX) : 0);
	}
	if (ud.configured) {
		ud_rx_arm();
	}
}

/* the next frame out, if the bulk IN endpoint is free; with ud_lock held */
static void
ud_tx_kick_locked(void)
{
	while (!ud.tx_busy && ud.txq_count > 0 && ud.configured) {
		mbuf_t m = ud.txq[ud.txq_head];
		size_t len = mbuf_pkthdr_len(m);

		ud.txq_head = (ud.txq_head + 1) % UD_TXQ;
		ud.txq_count--;
		if (len > ETHER_MAX_LEN - ETHER_CRC_LEN) {
			mbuf_freem(m);
			continue;
		}
		if (ud.ncm) {
			/* a block of one frame: NTH16 at 0, NDP16 at 12 (the frame and the end of the table), the frame at 28 */
			volatile uint8_t *b = (volatile uint8_t *)(ud.dma + UD_TX);
			uint32_t total = NCM_TX_DGRAM_AT + (uint32_t)len;

			mbuf_copydata(m, 0, len, (void *)(ud.dma + UD_TX + NCM_TX_DGRAM_AT));
			if ((total % 512) == 0) {
				b[total++] = 0;         /* (the block a byte longer, so that a short packet ends it) */
			}
			const uint16_t h[] = { 0x434e, 0x484d, 12, ud.ntb_seq++, (uint16_t)total, 12,
				               0x434e, 0x304d, 16, 0, NCM_TX_DGRAM_AT, (uint16_t)len, 0, 0 };
			for (unsigned i = 0; i < sizeof(h) / sizeof(h[0]); i++) {
				b[2 * i] = (uint8_t)h[i];
				b[2 * i + 1] = (uint8_t)(h[i] >> 8);
			}
			len = total;
		} else {
			mbuf_copydata(m, 0, len, (void *)(ud.dma + UD_TX));
			if ((len % 512) == 0) {         /* a short packet ends the frame: one byte more instead of a zero-length one */
				((uint8_t *)(ud.dma + UD_TX))[len++] = 0;
			}
		}
		mbuf_freem(m);
		ud.tx_busy = true;
		ud.tx_frames++;
		ud_start_trb(EP_TX, UD_TRB_TX, UD_TX, (uint32_t)len, TRBCTL_NORMAL);
		if (!ud.xfer_active[EP_TX]) {
			ud.tx_busy = false;
			break;
		}
	}
}

static errno_t
ud_if_output(ifnet_t ifp, mbuf_t m)
{
	lck_mtx_lock(&ud_lock);
	if (ud.txq_count == UD_TXQ || !ud.configured || ud.data_alt != 1) {
		lck_mtx_unlock(&ud_lock);
		mbuf_freem(m);
		ud.tx_dropped++;
		ifnet_stat_increment_out(ifp, 0, 0, 1);
		return 0;
	}
	ifnet_stat_increment_out(ifp, 1, mbuf_pkthdr_len(m), 0);
	ud.txq[(ud.txq_head + ud.txq_count) % UD_TXQ] = m;
	ud.txq_count++;
	ud_tx_kick_locked();
	lck_mtx_unlock(&ud_lock);
	return 0;
}

static errno_t
ud_if_ioctl(ifnet_t ifp, unsigned long cmd, void *data)
{
	switch (cmd) {
	case SIOCGIFMEDIA32:
	case SIOCGIFMEDIA64: {
		struct ifmediareq *ifmr = (struct ifmediareq *)data;
		bool up = ud.configured && ud.data_alt == 1;

		ifmr->ifm_current = IFM_ETHER | IFM_AUTO;
		ifmr->ifm_active = up ? (IFM_ETHER | IFM_1000_T | IFM_FDX) : (IFM_ETHER | IFM_AUTO);
		ifmr->ifm_mask = 0;
		ifmr->ifm_status = IFM_AVALID | (up ? IFM_ACTIVE : 0);
		ifmr->ifm_count = 0;
		return 0;
	}
	case SIOCSIFADDR:
	case SIOCAIFADDR:
		ifnet_set_flags(ifp, IFF_UP, IFF_UP);
		return 0;
	case SIOCSIFFLAGS:
	case SIOCADDMULTI:
	case SIOCDELMULTI:
		return 0;
	default:
		return EOPNOTSUPP;
	}
}

static void
ud_if_detach(__unused ifnet_t ifp)
{
}

/* one IPv4 address on ue0, from the kernel (SIOCAIFADDR: a second one is an alias) */
static errno_t
ud_add_address(uint32_t address, uint32_t mask)
{
	struct ifaliasreq ifra;
	struct sockaddr_in *a;
	socket_t so = NULL;
	errno_t err;

	err = sock_socket(PF_INET, SOCK_DGRAM, 0, NULL, NULL, &so);
	if (err != 0) {
		return err;
	}
	bzero(&ifra, sizeof(ifra));
	strlcpy(ifra.ifra_name, "ue0", sizeof(ifra.ifra_name));
	a = (struct sockaddr_in *)&ifra.ifra_addr;
	a->sin_len = sizeof(*a);
	a->sin_family = AF_INET;
	a->sin_addr.s_addr = htonl(address);
	a = (struct sockaddr_in *)&ifra.ifra_mask;
	a->sin_len = sizeof(*a);
	a->sin_family = AF_INET;
	a->sin_addr.s_addr = htonl(mask);
	a = (struct sockaddr_in *)&ifra.ifra_broadaddr;
	a->sin_len = sizeof(*a);
	a->sin_family = AF_INET;
	a->sin_addr.s_addr = htonl(address | ~mask);
	err = sock_ioctl(so, SIOCAIFADDR, &ifra);
	sock_close(so);
	return err;
}

static void
ud_if_create(void)
{
	struct ifnet_init_eparams init;
	errno_t err;

	bzero(&init, sizeof(init));
	init.ver = IFNET_INIT_CURRENT_VERSION;
	init.len = sizeof(init);
	init.flags = IFNET_INIT_LEGACY;
	init.uniqueid = "hakios-usb-ecm";
	init.uniqueid_len = sizeof("hakios-usb-ecm") - 1;
	init.name = "ue";
	init.unit = 0;
	init.family = IFNET_FAMILY_ETHERNET;
	init.type = IFT_ETHER;
	init.output = ud_if_output;
	init.demux = ether_demux;
	init.add_proto = ether_add_proto;
	init.del_proto = ether_del_proto;
	init.check_multi = ether_check_multi;
	init.framer_extended = ether_frameout_extended;
	init.ioctl = ud_if_ioctl;
	init.detach = ud_if_detach;
	init.broadcast_addr = etherbroadcastaddr;
	init.broadcast_len = ETHER_ADDR_LEN;
	if (ifnet_allocate_extended(&init, &ud.ifp) != 0) {
		say("usb: 2: ue0 could not be made\n");
		ud.ifp = NULL;
		return;
	}
	ifnet_set_addrlen(ud.ifp, ETHER_ADDR_LEN);
	ifnet_set_hdrlen(ud.ifp, ETHER_HDR_LEN);
	ifnet_set_mtu(ud.ifp, ETHERMTU);
	ifnet_set_baudrate(ud.ifp, 480000000);
	ifnet_set_offload(ud.ifp, 0);
	ifnet_set_flags(ud.ifp, IFF_BROADCAST | IFF_SIMPLEX | IFF_MULTICAST, 0xffff);
	if (ifnet_attach(ud.ifp, NULL) != 0) {
		say("usb: 2: ue0 could not be attached\n");
		ifnet_release(ud.ifp);
		ud.ifp = NULL;
		return;
	}
	ifnet_set_lladdr(ud.ifp, ud_phone_mac, ETHER_ADDR_LEN);
	bpfattach(ud.ifp, DLT_EN10MB, ETHER_HDR_LEN);
	err = proto_plumb(PF_INET, ud.ifp);
	if (err == 0) {
		err = ud_add_address(0xc0a80702, 0xffffff00);           /* 192.168.7.2/24 */
	}
	errno_t err2 = err == 0 ? ud_add_address(0xa9fe0702, 0xffff0000) : err;   /* 169.254.7.2/16 */
	ifnet_set_flags(ud.ifp, IFF_UP | IFF_RUNNING, IFF_UP | IFF_RUNNING);
	say("usb: 2: ue0 made (%s): 192.168.7.2/24 %s, 169.254.7.2/16 %s\n", ud.ncm ? "CDC-NCM" : "CDC-ECM", err ? "NOT SET" : "set",
	    err2 ? "NOT SET" : "set");
}

/* a reset or a disconnect (Linux dwc3_gadget_reset_interrupt / _disconnect_interrupt): back to waiting for a SETUP */
static void
ud_bus_reset(const char *why)
{
	static const unsigned data_eps[] = { EP_RX, EP_TX, EP_INT };
	bool was = ud.configured && ud.data_alt == 1;

	lck_mtx_lock(&ud_lock);
	ud.configured = false;
	for (unsigned i = 0; i < sizeof(data_eps) / sizeof(data_eps[0]); i++) {
		unsigned ep = data_eps[i];

		if (ud.xfer_active[ep]) {
			ud_epcmd(ep, DEPCMD_ENDTRANSFER | DEPCMD_FORCERM | ((uint32_t)ud.xfer_res[ep] << 16), 0, 0, 0);
			ud.xfer_active[ep] = false;
			delay(200);
		}
		ud_epcmd(ep, DEPCMD_CLEARSTALL, 0, 0, 0);
	}
	ud.tx_busy = false;
	lck_mtx_unlock(&ud_lock);
	dwc_wr(DALEPENA, dwc_rd(DALEPENA) & 3u);
	if (ud.xfer_active[1]) {
		ud_epcmd(1, DEPCMD_ENDTRANSFER | DEPCMD_FORCERM | ((uint32_t)ud.xfer_res[1] << 16), 0, 0, 0);
		ud.xfer_active[1] = false;
	}
	ud.data_alt = 0;
	ud.notify_stage = 0;
	ud.speed_due = ud.link_due = false;
	if (ud.state != EP0_SETUP || !ud.xfer_active[0]) {
		if (ud.xfer_active[0]) {
			ud_epcmd(0, DEPCMD_ENDTRANSFER | DEPCMD_FORCERM | ((uint32_t)ud.xfer_res[0] << 16), 0, 0, 0);
			ud.xfer_active[0] = false;
		}
		ud_start_setup();
	}
	if (was) {
		ud_link_event(false);
	}
	ud.resets++;
	if (ud.resets < 20) {
		say("usb: 2: %s (%u): back to waiting for the computer\n", why, ud.resets);
	}
}

static void
ud_event(uint32_t ev)
{
	if (ev & 1) {                                   /* a device event */
		uint32_t type = (ev >> 8) & 0xf;

		if (type == 1) {                        /* USB reset */
			dwc_wr(DCFG, dwc_rd(DCFG) & ~(0x7fu << 3));
			ud_bus_reset("bus reset");
		} else if (type == 2) {                 /* connect done: ep0 to 64 bytes at high or full speed */
			ud_epcmd(0, DEPCMD_SETEPCONFIG, (64u << 3) | (2u << 30), (1u << 8) | (1u << 10), 0);
			ud_epcmd(1, DEPCMD_SETEPCONFIG, (64u << 3) | (2u << 30), (1u << 8) | (1u << 10) | (1u << 25), 0);
			ud.connects++;
			say("usb: 2: connected to the computer, speed %u\n", dwc_rd(DSTS) & 7);
		} else if (type == 0) {
			ud_bus_reset("disconnected");
		}
		return;
	}
	unsigned ep = (ev >> 1) & 0x1f, type = (ev >> 6) & 0xf, status = (ev >> 12) & 0xf;

	if (type == 1 && ep < 6) {
		ud.xfer_active[ep] = false;             /* XferComplete: the one TRB is done */
	}
	if (ep == EP_INT && type == 1) {
		if (ud.notes_read++ < 16) {
			say("usb: 2: notification %#x read at %u us\n", ((const uint8_t *)(ud.dma + UD_NOTIFY))[1], ud_us());
		}
		ud_notify_kick();
		return;
	}
	if (ep == EP_TX && type == 3) {
		/* XferNotReady on bulk IN: the computer is asking for frames (its reads are out), nothing queued */
		if (ud.tx_asks++ < 8) {
			say("usb: 2: the computer reads bulk IN at %u us (alt %u)\n", ud_us(), ud.data_alt);
		}
		return;
	}
	if (ep == EP_RX && type == 1) {
		ud_rx_done();
		return;
	}
	if (ep == EP_TX && type == 1) {
		lck_mtx_lock(&ud_lock);
		ud.tx_busy = false;
		ud_tx_kick_locked();
		lck_mtx_unlock(&ud_lock);
		return;
	}
	if (ep > 1) {
		return;
	}
	/* the control transfers (Linux dwc3 ep0.c): SETUP done -> the request; its status stage on XferNotReady */
	if (type == 1) {
		switch (ud.state) {
		case EP0_SETUP:
			ud_setup();
			break;
		case EP0_DATA:
			ud.state = EP0_WAIT_STATUS3;
			break;
		case EP0_STATUS:
			ud_start_setup();
			break;
		default:
			break;
		}
		return;
	}
	if (type == 3 && status == 2 && (ud.state == EP0_WAIT_STATUS2 || ud.state == EP0_WAIT_STATUS3)) {
		uint32_t ctl = ud.state == EP0_WAIT_STATUS3 ? TRBCTL_STATUS3 : TRBCTL_STATUS2;

		ud.state = EP0_STATUS;
		ud_start(ep, UD_DATA, 0, ctl);
	}
}

static void
ud_poll_thread(__unused void *arg, __unused wait_result_t wr)
{
	uint32_t ticks = 0;

	for (;;) {
		uint32_t count = dwc_rd(GEVNTCOUNT) & 0xffff;

		/* the link as the controller sees it, every 5 s for the first minute, then every minute */
		if (ticks++ % (ticks < 60000 ? 5000 : 60000) == 0) {
			uint32_t dsts = dwc_rd(DSTS);
			say("usb: 2: +%us DSTS %#x (link state %u, speed %u, %s) DCTL %#x DCFG %#x pending %u, events %u, setups %u, "
			    "connects %u, resets %u, configured %d alt %u, rx %llu tx %llu\n", ticks / 1000, dsts, (dsts >> 18) & 0xf, dsts & 7,
			    dsts & DSTS_DEVCTRLHLT ? "halted" : "running", dwc_rd(DCTL), dwc_rd(DCFG), count, ud.events, ud.setups, ud.connects,
			    ud.resets, ud.configured, ud.data_alt, ud.rx_frames, ud.tx_frames);
			if (ud.configured) {
				volatile uint32_t *rx = (volatile uint32_t *)(ud.dma + UD_TRB_RX), *tx = (volatile uint32_t *)(ud.dma + UD_TRB_TX),
				    *in = (volatile uint32_t *)(ud.dma + UD_TRB_INT);
				say("usb: 2:   TRBs: rx %#x/%#x %s, tx %#x/%#x %s, notify %#x/%#x %s; busy %d txq %u dropped %llu\n", rx[2], rx[3],
				    ud.xfer_active[EP_RX] ? "active" : "idle", tx[2], tx[3], ud.xfer_active[EP_TX] ? "active" : "idle", in[2], in[3],
				    ud.xfer_active[EP_INT] ? "active" : "idle", ud.tx_busy, ud.txq_count, ud.tx_dropped);
			}
		}

		/*
		 * Where the controller writes is its own: taken over without a reset, it goes on from where it was in U-Boot's
		 * buffer (12-04, usbnet3: 124 bytes in), and ours read from 0 ran 31 events late -- every SETUP answered long after
		 * the computer gave up. An event is never 0, and ours are cleared once read: an empty entry where the next one
		 * should be means the controller is elsewhere, and the first one written after it is where.
		 */
		if (count && *(volatile uint32_t *)(ud.dma + UD_EVT + ud.evt_pos) == 0) {
			for (uint32_t k = 4; k < UD_EVT_SIZE; k += 4) {
				uint32_t at = (ud.evt_pos + k) % UD_EVT_SIZE;

				if (*(volatile uint32_t *)(ud.dma + UD_EVT + at) != 0) {
					say("usb: 2: the controller writes its events %u bytes in: read from there\n", at);
					ud.evt_pos = at;
					break;
				}
			}
		}
		for (uint32_t done = 0; done < count; done += 4) {
			volatile uint32_t *slot = (volatile uint32_t *)(ud.dma + UD_EVT + ud.evt_pos);
			uint32_t ev = *slot;

			*slot = 0;
			ud.evt_pos = (ud.evt_pos + 4) % UD_EVT_SIZE;
			if (ud.events++ < 120) {
				say("usb: 2: event %#x\n", ev);
			}
			if (ev != 0) {
				ud_event(ev);
			}
		}
		if (count) {
			dwc_wr(GEVNTCOUNT, count);
		}
		ud_sleep_ms(1);
	}
}

/*
 * Take the controller from U-Boot's device: halt it (not reset: the PHY and the core's clocking stay as U-Boot set them,
 * as Bergamota found the SDM845 needs), our event buffer, endpoint 0, run. The computer sees the fastboot device go and
 * ours come.
 */
static bool
ud_take(void)
{
	uint32_t dsts0 = dwc_rd(DSTS), count;
	int i;

	dwc_wr(DEVTEN, 0);
	dwc_wr(DCTL, dwc_rd(DCTL) & ~DCTL_RUN_STOP);
	for (i = 0; i < 500 && !(dwc_rd(DSTS) & DSTS_DEVCTRLHLT); i++) {
		delay(1000);
	}
	dwc_wr(DALEPENA, 0);
	say("usb: 2: U-Boot's device halted %s after %d ms (DSTS %#x, then %#x)\n", dwc_rd(DSTS) & DSTS_DEVCTRLHLT ? "" : "NOT", i,
	    dsts0, dwc_rd(DSTS));
	if (!(dwc_rd(DSTS) & DSTS_DEVCTRLHLT)) {
		return false;
	}
	dwc_wr(GEVNTADRLO, (uint32_t)(ud.dma_pa + UD_EVT));
	dwc_wr(GEVNTADRHI, (uint32_t)((ud.dma_pa + UD_EVT) >> 32));
	dwc_wr(GEVNTSIZ, (1u << 31) | UD_EVT_SIZE);    /* its interrupt masked: polled */
	count = dwc_rd(GEVNTCOUNT) & 0xffff;
	if (count) {
		dwc_wr(GEVNTCOUNT, count);
	}
	ud.evt_pos = 0;
	dwc_wr(DCFG, dwc_rd(DCFG) & ~(0x7fu << 3));    /* address 0; the speed U-Boot set (high) kept */
	dwc_wr(DEVTEN, 0x7 | (1u << 3) | (1u << 4) | (1u << 9));       /* disconnect, reset, connect done, link, wakeup, error */
	if (ud_epcmd(0, DEPCMD_DEPSTARTCFG, 0, 0, 0) ||
	    ud_epcmd(0, DEPCMD_SETEPCONFIG, 512u << 3, (1u << 8) | (1u << 10), 0) ||
	    ud_epcmd(0, DEPCMD_SETTRANSFRESOURCE, 1, 0, 0) ||
	    ud_epcmd(1, DEPCMD_SETEPCONFIG, 512u << 3, (1u << 8) | (1u << 10) | (1u << 25), 0) ||
	    ud_epcmd(1, DEPCMD_SETTRANSFRESOURCE, 1, 0, 0)) {
		say("usb: 2: endpoint 0 could not be set up\n");
		return false;
	}
	dwc_wr(DALEPENA, 0x3);
	ud_start_setup();
	*(volatile uint32_t *)(ud.qs + QS_HS_PHY_CTRL) |= QS_UTMI_OTG_VBUS_VALID | QS_SW_SESSVLD_SEL;
	*(volatile uint32_t *)(ud.qs + QS_SS_PHY_CTRL) |= QS_LANE0_PWR_PRESENT;
	__asm__ volatile ("dsb sy" ::: "memory");
	dwc_wr(DCTL, dwc_rd(DCTL) | DCTL_RUN_STOP);
	for (i = 0; i < 500 && (dwc_rd(DSTS) & DSTS_DEVCTRLHLT); i++) {
		delay(1000);
	}
	say("usb: 2: ours now: running %s after %d ms (DSTS %#x), events at %#llx\n", dwc_rd(DSTS) & DSTS_DEVCTRLHLT ? "NOT" : "", i,
	    dwc_rd(DSTS), ud.dma_pa + UD_EVT);
	return !(dwc_rd(DSTS) & DSTS_DEVCTRLHLT);
}

static void
ud_start_thread(__unused void *arg, __unused wait_result_t wr)
{
	vm_offset_t cached = 0;
	thread_t thread;
	uint32_t ecm = 0;

	ud.ncm = !(PE_parse_boot_argn("usb_ecm", &ecm, sizeof(ecm)) && ecm != 0);
	/*
	 * bmNetworkCapabilities: a Mac's IONetworkInterface sets the packet filter right after the driver's enable, and with
	 * 0 here (no SetEthernetPacketFilter) that failed and took enable back four times in 25 ms, the interface UP but never
	 * RUNNING (12-04, usbnet8-13: configd's four SIOCSIFFLAGS, each a data setting on and off). 0x01 by default; Linux f_ncm 0x11.
	 */
	{
		uint32_t ncaps;

		uint32_t maxseg;

		PE_parse_boot_argn("usb_note", &ud_note_speed_first, sizeof(ud_note_speed_first));
		/*
		 * wMaxSegmentSize (bytes 44-45 of either descriptor): the Mac's setMaxPacketSize takes 1518 to wMaxSegmentSize + 4
		 * and turns down the rest, so 1514 left it one size only. 1518 by default; usb_maxseg= to try others.
		 */
		if (PE_parse_boot_argn("usb_maxseg", &maxseg, sizeof(maxseg)) && maxseg >= 1514 && maxseg <= 1600) {
			ud_ncm_cfg_desc[44] = ud_cfg_desc[44] = (uint8_t)maxseg;
			ud_ncm_cfg_desc[45] = ud_cfg_desc[45] = (uint8_t)(maxseg >> 8);
		}
		if (PE_parse_boot_argn("usb_ncaps", &ncaps, sizeof(ncaps))) {
			ud_ncm_cfg_desc[54] = (uint8_t)ncaps;
		}
	}
	ud_sleep_ms(ud_after_s * 1000);
	ud.dwc = usb_dwc;
	ud.qs = usb_qs;
	if (kmem_alloc_contig(kernel_map, &cached, UD_SIZE, PAGE_MASK, 0, 0, KMA_KOBJECT | KMA_ZERO | KMA_DATA,
	    VM_KERN_MEMORY_IOKIT) != KERN_SUCCESS) {
		say("usb: 2: no memory for the controller\n");
		return;
	}
	ud.dma_pa = kvtophys(cached);
	bzero((void *)cached, UD_SIZE);
	for (vm_offset_t line = cached; line < cached + UD_SIZE; line += 64) {
		__asm__ volatile ("dc civac, %0" : : "r" (line));
	}
	__asm__ volatile ("dsb sy");
	ud.dma = ml_io_map_unmappable(ud.dma_pa, UD_SIZE, VM_WIMG_WCOMB);
	if (ud.dma == 0) {
		say("usb: 2: the controller's memory could not be mapped uncached\n");
		return;
	}
	ud_if_create();
	if (ud.ifp == NULL) {
		return;
	}
	if (!loader_usb_claim()) {
		say("usb: 2: the loader did not let go of the controller (one of before, or none watching): taken all the same\n");
	} else {
		say("usb: 2: the loader has let go of the controller\n");
	}
	if (!ud_take()) {
		say("usb: 2: the controller could not be taken; USB Ethernet is off\n");
		return;
	}
	ud.running = true;
	if (kernel_thread_start(ud_poll_thread, NULL, &thread) == KERN_SUCCESS) {
		thread_deallocate(thread);
	}
}

/* kern.hakios.usb: the link */
static int
ud_sysctl SYSCTL_HANDLER_ARGS
{
#pragma unused(oidp, arg1, arg2)
	char buf[320];
	int n = snprintf(buf, sizeof(buf), "running=%d configured=%d alt=%u connects=%u resets=%u setups=%u events=%u rx=%llu tx=%llu "
	    "dropped=%llu txq=%u busy=%d cmdfails=%u DSTS=%#x", ud.running, ud.configured, ud.data_alt, ud.connects, ud.resets,
	    ud.setups, ud.events, ud.rx_frames, ud.tx_frames, ud.tx_dropped, ud.txq_count, ud.tx_busy, ud.cmd_fails,
	    ud.running ? dwc_rd(DSTS) : 0);
	return SYSCTL_OUT(req, buf, (size_t)n + 1);
}
SYSCTL_PROC(_kern_hakios, OID_AUTO, usb, CTLTYPE_STRING | CTLFLAG_RD | CTLFLAG_LOCKED, 0, 0, ud_sysctl, "A",
    "the USB Ethernet link (usb=2)");

static void
usb_init(void)
{
	uint32_t usb = 0, after = 40;

	if (!PE_parse_boot_argn("usb", &usb, sizeof(usb)) || usb == 0) {
		return;
	}
	if (PE_parse_boot_argn("usb_after", &after, sizeof(after)) && (after < 5 || after > 600)) {
		after = 40;
	}
	if (!usb_probe() || usb < 2) {
		return;
	}
	ud_after_s = after;
	thread_t thread;
	if (kernel_thread_start(ud_start_thread, NULL, &thread) == KERN_SUCCESS) {
		thread_deallocate(thread);
	}
	say("usb: 2: the controller is to be taken %u s from now (usb_after)\n", after);
}
STARTUP(EARLY_BOOT, STARTUP_RANK_LAST, usb_init);
