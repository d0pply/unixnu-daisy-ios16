/*
 * VINCE internal eMMC root device (read-only).
 *
 * SDCC1 on the MSM8953 is an SDHCI 3.0 host (0x07824900) behind Qualcomm's MCI core (0x07824000). LK leaves it
 * unusable: the card asleep (CMD5), the core switched back to MCI mode, VENDOR_SPEC forcing HS400 with the DLL
 * in reset, and the card clock (the GCC SDCC1 apps RCG; the MSM SDHCI ignores its own divider) at 384 MHz. So this
 * driver re-initialises host and card from scratch, the sequence proven with the shim's monitor
 * (vince-bringup/shim/mmc.c, 2026-10-24):
 *   GCC RCG to 50 MHz, MCI core reset, HC_MODE, power-request acks, VENDOR_SPEC (no HS400 select, default MCLK,
 *   1.8 V pads), 1.8 V signalling, 400 kHz with a delay after every SDHCI write (the host runs on the card clock),
 *   CMD0 CMD1 CMD2 CMD3 CMD7, CMD6 to 8-bit and High Speed (volatile EXT_CSD bytes only), 50 MHz.
 * Data moves by PIO through the buffer data port, polled, one command at a time; no DMA, no interrupts.
 *
 * It finds one GPT partition by name (boot-arg mmcroot=, default "userdata") and exposes it as the BSD disk
 * mmcroot0 (rmmcroot0) with 512-byte sectors. Root on it with rd=mmcroot0. mmcprobe=1 (with any other root) only
 * initialises it and logs the partition and the filesystem signature found on it. Writes are refused, and no
 * command that writes the card's data (CMD24/25) exists here.
 */
#if defined(ARM64_BOARD_CONFIG_BCM2837)
#include <sys/param.h>
#include <sys/systm.h>
#include <sys/buf.h>
#include <sys/conf.h>
#include <sys/disk.h>
#include <sys/errno.h>
#include <sys/proc.h>
#include <sys/uio.h>
#include <miscfs/devfs/devfs.h>
#include <kern/locks.h>
#include <kern/clock.h>
#include <pexpert/pexpert.h>
#include <libkern/libkern.h>

/* osfmk/arm/machine_routines.h, not exported to the BSD layer */
extern vm_offset_t ml_io_map(vm_offset_t phys_addr, vm_size_t size);
extern uint64_t kvtophys(vm_offset_t addr);
extern void flush_dcache(vm_offset_t addr, unsigned count, int phys);

#define SDCC1_PHYS      0x07824000ul    /* MCI core; the SDHCI registers start at +0x900 */
#define GCC_SDCC1_PHYS  0x01842000ul    /* SDCC1 BCR, then the apps RCG at +4 */
#define HC              0x900u

/* MCI core */
#define MCI_POWER       0x000           /* bit 7: software reset of the whole SDCC */
#define MCI_STATUS2     0x06c           /* bit 0: MCI active */
#define MCI_HC_MODE     0x078           /* bit 0: SDHCI mode, bit 13: FF_CLK_SW_RST_DIS */
#define PWRCTL_STATUS   0x0dc           /* bus off/on, IO low/high requests */
#define PWRCTL_CLEAR    0x0e4
#define PWRCTL_CTL      0x0e8           /* bit 0: bus success, bit 2: IO success */

/* SDHCI, relative to HC */
#define SDMA_ADDR       0x00            /* SDMA system address */
#define BLKSZ           0x04            /* block size | block count << 16 */
#define ARG             0x08
#define XFER            0x0c            /* transfer mode | command << 16 */
#define RESP0           0x10
#define BUF             0x20
#define PSTATE          0x24
#define HOSTCTL         0x28            /* host control 1 | power << 8 */
#define CLKCTL          0x2c            /* clock | timeout << 16 | software reset << 24 */
#define INTSTS          0x30            /* normal | error << 16 */
#define INTEN           0x34
#define SIGEN           0x38
#define HOSTCTL2        0x3c            /* auto CMD12 error | host control 2 << 16 */
#define CAP0            0x40            /* capabilities low */
#define ADMA_ERR        0x54            /* ADMA error status */
#define ADMA_ADDR       0x58            /* ADMA2 system address low */
#define ADMA_ADDR_HI    0x5c            /* ADMA2 system address high */
#define HC_ADMA32       (2u << 3)       /* 32-bit ADMA2 in HOSTCTL */
#define VENDOR_SPEC     0x10c           /* MSM vendor register, on the SDHCI base for the v4 core too */

#define VS_MCLK_MASK    (3u << 8)
#define VS_MCLK_DFLT    (2u << 8)
#define VS_IO_PAD_EN    (1u << 15)
#define VS_IO_PAD_18V   (1u << 16)
#define VS_SELECT_IN    (0xfu << 18)    /* HC_SELECT_IN_EN (18) and HC_SELECT_IN (21:19) */

#define PS_CMD_INHIBIT  (1u << 0)
#define PS_DAT_INHIBIT  (1u << 1)
#define INT_CMD         (1u << 0)
#define INT_XFER        (1u << 1)
#define INT_DMA         (1u << 3)
#define INT_WRREADY     (1u << 4)
#define INT_RDREADY     (1u << 5)
#define INT_ERR         (1u << 15)
#define CLK_INT_EN      (1u << 0)
#define CLK_STABLE      (1u << 1)
#define CLK_SD_EN       (1u << 2)
#define TIMEOUT_MAX     (0xeu << 16)
#define RST_CMD         (1u << 25)
#define RST_DAT         (1u << 26)
#define HC_HISPEED      (1u << 2)
#define HC_8BIT         (1u << 5)
#define PWR_18V_ON      (0x0bu << 8)
#define HC2_18V         (1u << (16 + 3))

#define XM_DMA          (1u << 0)
#define XM_BLKCNT       (1u << 1)
#define XM_ACMD12       (1u << 2)
#define XM_READ         (1u << 4)
#define XM_MULTI        (1u << 5)

#define C_R136          0x01
#define C_R48           0x02
#define C_R48B          0x03
#define C_CRC           0x08
#define C_IDX           0x10
#define C_DATA          0x20
#define F_R1            (C_R48 | C_CRC | C_IDX)
#define F_R1B           (C_R48B | C_CRC | C_IDX)
#define F_R2            (C_R136 | C_CRC)
#define F_R3            C_R48

#define RCA             2u
#define OCR_SECTOR_18V  0x40ff8080u     /* sector mode, 2.7-3.6 V and 1.70-1.95 V */
#define R1_ERR          0xfd380080u     /* status errors that belong to the command itself */

/* GCC RCG settings (gcc-msm8953 ftbl): cfg = mode << 12 | src << 8 | (2 * div - 1), then M/N */
#define RCG_400K        0x2017u, 1u, 4u         /* XO 19.2 MHz / 12 * 1/4 */
#define RCG_50M         0x011fu, 0u, 0u         /* GPLL0 800 MHz / 16 */

#define SECTOR          512u
#define MAX_SECTORS     256u             /* per CMD18, = the bounce buffer */
#define MAX_IO          (1u << 20)      /* what the BSD layer may ask for at once */

static struct {
	vm_offset_t base;               /* SDCC1, core at +0, SDHCI at +HC */
	vm_offset_t gcc;
	uint32_t wdelay_us;             /* after each SDHCI write while the card clock is slow */
	uint32_t resp;
	uint32_t err;                   /* interrupt status (or the polled register) at the last failure */
	uint64_t first, nsect;          /* partition, in 512-byte sectors */
	uint32_t secsize;               /* logical sector size for the BSD layer */
	int bmajor, cmajor;
	dev_t bdev;
	bool ready;
	bool var_rw;
	uint32_t dma_phys;
	uint32_t adma_phys;
	bool use_dma;
} vm;

static uint32_t vince_mmc_bounce[MAX_SECTORS * SECTOR / 4] __attribute__((aligned(131072)));
struct vince_adma32_desc {
	uint16_t attr;
	uint16_t len;
	uint32_t addr;
} __attribute__((packed));
static struct vince_adma32_desc vince_mmc_adma[8] __attribute__((aligned(64)));

static LCK_GRP_DECLARE(vince_mmc_grp, "vince_mmc");
static LCK_MTX_DECLARE(vince_mmc_lock, &vince_mmc_grp);

static inline uint32_t
hc_rd(uint32_t off)
{
	return *(volatile uint32_t *)(vm.base + HC + off);
}

static inline void
hc_wr(uint32_t off, uint32_t v)
{
	*(volatile uint32_t *)(vm.base + HC + off) = v;
	if (vm.wdelay_us) {
		delay(vm.wdelay_us);
	}
}

static inline uint32_t
core_rd(uint32_t off)
{
	return *(volatile uint32_t *)(vm.base + off);
}

static inline void
core_wr(uint32_t off, uint32_t v)
{
	*(volatile uint32_t *)(vm.base + off) = v;
}

static inline void
rcg_wr(uint32_t i, uint32_t v)
{
	((volatile uint32_t *)(vm.gcc + 4))[i] = v;    /* CMD_RCGR, CFG, M, N, D */
}

static uint64_t
deadline_ms(uint32_t ms)
{
	uint64_t t;
	nanoseconds_to_absolutetime((uint64_t)ms * NSEC_PER_MSEC, &t);
	return mach_absolute_time() + t;
}

/* (*reg & mask) == want within ms; 0 or ETIMEDOUT (err = the last value) */
static int
mmc_poll(volatile uint32_t *reg, uint32_t mask, uint32_t want, uint32_t ms)
{
	uint64_t end = deadline_ms(ms);
	for (;;) {
		uint32_t v = *reg;
		if ((v & mask) == want) {
			return 0;
		}
		if (mach_absolute_time() > end) {
			vm.err = v;
			return ETIMEDOUT;
		}
	}
}

#define HCREG(o)        ((volatile uint32_t *)(vm.base + HC + (o)))
#define COREREG(o)      ((volatile uint32_t *)(vm.base + (o)))

static int
wait_int(uint32_t mask, uint32_t ms)
{
	uint64_t end = deadline_ms(ms);
	for (;;) {
		uint32_t s = hc_rd(INTSTS);
		if (s & INT_ERR) {
			vm.err = s;
			return EIO;
		}
		if (s & mask) {
			hc_wr(INTSTS, s & mask);
			return 0;
		}
		if (mach_absolute_time() > end) {
			vm.err = s | 0x8000u;           /* bit 15 without error bits: our own timeout */
			return ETIMEDOUT;
		}
	}
}

/* The MSM core asks for bus power / IO voltage changes to be confirmed (Linux does it from its pwr_irq). */
static void
pwrctl_ack(void)
{
	uint32_t s = core_rd(PWRCTL_STATUS);
	if (s) {
		core_wr(PWRCTL_CLEAR, s);
		core_wr(PWRCTL_CTL, ((s & 3) ? 1u : 0) | ((s & 0xc) ? 4u : 0));
	}
}

/* After any error SDHCI wants its CMD and DAT state machines reset. */
static void
recover(void)
{
	hc_wr(INTSTS, ~0u);
	hc_wr(CLKCTL, hc_rd(CLKCTL) | RST_CMD | RST_DAT);
	(void)mmc_poll(HCREG(CLKCTL), RST_CMD | RST_DAT, 0, 100);
	hc_wr(INTSTS, ~0u);
}

static int
mmc_cmd(uint32_t idx, uint32_t arg, uint32_t flags, uint32_t xfer, uint32_t blocks)
{
	uint32_t busy = PS_CMD_INHIBIT | ((flags & C_DATA) || (flags & 3) == C_R48B ? PS_DAT_INHIBIT : 0);
	int error = mmc_poll(HCREG(PSTATE), busy, 0, 100);
	if (error) {
		return error;
	}
	hc_wr(INTSTS, ~0u);
	if (flags & C_DATA) {
		hc_wr(BLKSZ, (7u << 12) | SECTOR | (blocks << 16));
	}
	hc_wr(ARG, arg);
	hc_wr(XFER, xfer | ((idx << 8 | flags) << 16));
	error = wait_int(INT_CMD, 100);
	if (error) {
		return error;
	}
	vm.resp = hc_rd(RESP0);
	if ((flags & 3) == C_R48B) {
		error = wait_int(INT_XFER, 1000);
	}
	return error;
}

static int
mmc_state(void)
{
	if (mmc_cmd(13, RCA << 16, F_R1, 0, 0)) {
		recover();
		return -1;
	}
	return (int)((vm.resp >> 9) & 0xf);
}

static int
rcg_set(uint32_t cfg, uint32_t m, uint32_t n)
{
	rcg_wr(1, cfg);
	if (n) {
		rcg_wr(2, m);
		rcg_wr(3, ~(n - m) & 0xff);
		rcg_wr(4, ~n & 0xff);
	}
	rcg_wr(0, 1);                                   /* UPDATE */
	return mmc_poll((volatile uint32_t *)(vm.gcc + 4), 1, 0, 10);
}

static int
set_clock(uint32_t cfg, uint32_t m, uint32_t n, uint32_t wdelay_us)
{
	hc_wr(CLKCTL, TIMEOUT_MAX | CLK_INT_EN);        /* card clock off while the RCG switches */
	if (rcg_set(cfg, m, n)) {
		return EIO;
	}
	vm.wdelay_us = wdelay_us;
	if (mmc_poll(HCREG(CLKCTL), CLK_STABLE, CLK_STABLE, 20)) {
		return EIO;
	}
	hc_wr(CLKCTL, TIMEOUT_MAX | CLK_INT_EN | CLK_SD_EN);
	delay(100);
	return 0;
}

/* CMD6 WRITE_BYTE of a volatile EXT_CSD byte, then CMD13 for SWITCH_ERROR */
static int
switch_byte(uint32_t index, uint32_t value)
{
	if (mmc_cmd(6, 3u << 24 | index << 16 | value << 8, F_R1B, 0, 0)) {
		return EIO;
	}
	return (mmc_state() == 4 && !(vm.resp & 0x80)) ? 0 : EIO;
}

static int
mmc_card_init(void)
{
	int step = 0;
	uint64_t end;
#define STEP(n, cond) do { step = (n); if (cond) goto fail; } while (0)

	vm.wdelay_us = 0;
	printf("DAISY MMC: s0 pre-rcg CMD=0x%08x CFG=0x%08x CLKCTL=0x%08x\n",
	    *(volatile uint32_t *)(vm.gcc + 4), *(volatile uint32_t *)(vm.gcc + 8), hc_rd(CLKCTL));
	hc_wr(CLKCTL, TIMEOUT_MAX | CLK_INT_EN);
	printf("DAISY MMC: s1 rcg_set(50M)...\n");
	STEP(1, rcg_set(RCG_50M));                      /* a fast MCLK for the core reset */
	printf("DAISY MMC: s1b delay(10)...\n");
	delay(10);
	printf("DAISY MMC: s2 MCI_POWER reset...\n");
	core_wr(MCI_POWER, core_rd(MCI_POWER) | 0x80);
	STEP(2, mmc_poll(COREREG(MCI_STATUS2), 1, 0, 10) || mmc_poll(COREREG(MCI_POWER), 0x80, 0, 10));
	printf("DAISY MMC: s2b HC_MODE + VENDOR_SPEC...\n");
	core_wr(MCI_HC_MODE, 1);
	core_wr(MCI_HC_MODE, 1 | 1u << 13);
	pwrctl_ack();
	hc_wr(VENDOR_SPEC, (hc_rd(VENDOR_SPEC) & ~(VS_SELECT_IN | VS_MCLK_MASK)) |
	    VS_MCLK_DFLT | VS_IO_PAD_EN | VS_IO_PAD_18V);
	hc_wr(SIGEN, 0);                                /* polled */
	hc_wr(INTEN, 0x03ff003bu);                      /* cmd, xfer, rd/wr ready, all errors */
	hc_wr(HOSTCTL, PWR_18V_ON);
	delay(1000);
	pwrctl_ack();
	hc_wr(HOSTCTL2, HC2_18V);
	delay(1000);
	pwrctl_ack();
	printf("DAISY MMC: s3 set_clock(400K)...\n");
	STEP(3, set_clock(RCG_400K, 10));               /* 10 us = 4 card clocks after each write */
	delay(1000);
	printf("DAISY MMC: s4 CMD0/CMD1...\n");

	STEP(4, mmc_cmd(0, 0, 0, 0, 0));
	delay(1000);
	end = deadline_ms(1000);
	for (;;) {
		STEP(5, mmc_cmd(1, OCR_SECTOR_18V, F_R3, 0, 0));
		if (vm.resp & 0x80000000u) {
			break;
		}
		STEP(6, mach_absolute_time() > end);
		delay(1000);
	}
	STEP(7, mmc_cmd(2, 0, F_R2, 0, 0));
	if (mmc_cmd(3, RCA << 16, F_R1, 0, 0)) {
		/* the controller can miss CMD3's response (seen in the shim); the card state decides */
		recover();
		STEP(8, mmc_state() != 3);
	}
	STEP(9, mmc_cmd(7, RCA << 16, F_R1B, 0, 0));
	STEP(10, switch_byte(183, 2));                  /* BUS_WIDTH: 8-bit SDR */
	hc_wr(HOSTCTL, PWR_18V_ON | HC_8BIT);
	STEP(11, switch_byte(185, 1));                  /* HS_TIMING: High Speed */
	hc_wr(HOSTCTL, PWR_18V_ON | HC_8BIT | HC_HISPEED);
	STEP(12, set_clock(RCG_50M, 0));
	STEP(13, mmc_state() != 4);
	{
		unsigned dma_opt = 1;
		PE_parse_boot_argn("mmcdma", &dma_opt, sizeof(dma_opt));
		uint32_t cap0 = hc_rd(CAP0);
		uint64_t p0 = kvtophys((vm_offset_t)vince_mmc_bounce);
		uint64_t p1 = kvtophys((vm_offset_t)vince_mmc_bounce + sizeof(vince_mmc_bounce) - 1);
		uint64_t ap = kvtophys((vm_offset_t)vince_mmc_adma);
		if (dma_opt && p0 && ap && (p1 - p0 == sizeof(vince_mmc_bounce) - 1) &&
		    p1 <= 0xffffffffULL && ap <= 0xffffffffULL) {
			vm.dma_phys = (uint32_t)p0;
			vm.adma_phys = (uint32_t)ap;
			vm.use_dma = true;
			printf("DAISY MMC: ADMA2 enabled (cap0=0x%08x data=0x%08x desc=0x%08x)\n",
			    cap0, vm.dma_phys, vm.adma_phys);
		} else {
			printf("DAISY MMC: ADMA2 off (opt=%u cap0=0x%08x p0=0x%llx p1=0x%llx), PIO\n",
			    dma_opt, cap0, p0, p1);
		}
	}
	return 0;
fail:
	printf("VINCE MMC: init failed at step %d (status 0x%08x)\n", step, vm.err);
	recover();
	return EIO;
#undef STEP
}

/* n (1..MAX_SECTORS) sectors at lba into the bounce buffer */
static int
mmc_read_sectors(uint64_t lba, uint32_t n)
{
	if (lba > UINT32_MAX || n == 0 || n > MAX_SECTORS) {
		return EINVAL;
	}
	if (vm.use_dma) {
		uint32_t bytes = n * SECTOR;
		uint32_t left = bytes;
		uint32_t addr = vm.dma_phys;
		uint32_t idx = 0;
		while (left > 0 && idx < 8) {
			uint32_t chunk = left > 32768u ? 32768u : left;
			bool last = (chunk == left);
			vince_mmc_adma[idx].attr = last ? 0x0023u : 0x0021u;
			vince_mmc_adma[idx].len = (uint16_t)chunk;
			vince_mmc_adma[idx].addr = addr;
			addr += chunk;
			left -= chunk;
			idx++;
		}
		flush_dcache((vm_offset_t)vince_mmc_adma, idx * sizeof(vince_mmc_adma[0]), 0);
		flush_dcache((vm_offset_t)vince_mmc_bounce, bytes, 0);
		hc_wr(HOSTCTL, PWR_18V_ON | HC_8BIT | HC_HISPEED | HC_ADMA32);
		hc_wr(ADMA_ADDR, vm.adma_phys);
		hc_wr(ADMA_ADDR_HI, 0);
		uint32_t xm = XM_DMA | XM_READ | XM_BLKCNT | (n > 1 ? XM_MULTI | XM_ACMD12 : 0);
		int error = mmc_cmd(n > 1 ? 18 : 17, (uint32_t)lba, F_R1 | C_DATA, xm, n);
		if (!error && (vm.resp & R1_ERR)) {
			vm.err = vm.resp;
			error = EIO;
		}
		uint64_t end = deadline_ms(2000);
		while (!error) {
			uint32_t s = hc_rd(INTSTS);
			if (s & INT_ERR) {
				vm.err = s;
				error = EIO;
				break;
			}
			if (s & INT_XFER) {
				hc_wr(INTSTS, s & (INT_XFER | INT_DMA));
				break;
			}
			if (mach_absolute_time() > end) {
				vm.err = s | 0x8000u;
				error = ETIMEDOUT;
				break;
			}
		}
		if (!error) {
			flush_dcache((vm_offset_t)vince_mmc_bounce, bytes, 0);
			return 0;
		}
		uint32_t adma_err = hc_rd(ADMA_ERR);
		printf("DAISY MMC: ADMA2 failed (err=%d sts=0x%08x admaerr=0x%08x), falling back to PIO\n",
		    error, vm.err, adma_err);
		hc_wr(HOSTCTL, PWR_18V_ON | HC_8BIT | HC_HISPEED);
		recover();
		vm.use_dma = false;
	}
	uint32_t xm = XM_READ | XM_BLKCNT | (n > 1 ? XM_MULTI | XM_ACMD12 : 0);
	int error = mmc_cmd(n > 1 ? 18 : 17, (uint32_t)lba, F_R1 | C_DATA, xm, n);
	if (!error && (vm.resp & R1_ERR)) {
		vm.err = vm.resp;
		error = EIO;
	}
	uint32_t *w = vince_mmc_bounce;
	for (uint32_t b = 0; !error && b < n; b++) {
		error = wait_int(INT_RDREADY, 1000);
		for (uint32_t i = 0; !error && i < SECTOR / 4; i++) {
			*w++ = hc_rd(BUF);
		}
	}
	if (!error) {
		error = wait_int(INT_XFER, 1000);
	}
	if (error) {
		printf("VINCE MMC: read of %u sectors at 0x%llx failed (status 0x%08x)\n", n, lba, vm.err);
		recover();
	}
	return error;
}

static uint32_t
crc32_le(const uint8_t *p, size_t n)
{
	uint32_t c = 0xffffffffu;
	while (n--) {
		c ^= *p++;
		for (int k = 0; k < 8; k++) {
			c = (c >> 1) ^ (0xedb88320u & (0u - (c & 1)));
		}
	}
	return ~c;
}

static int
mmc_find_partition(const char *want)
{
	static uint8_t hdr[SECTOR];
	const uint8_t *b = (const uint8_t *)vince_mmc_bounce;
	int error = mmc_read_sectors(1, 1);
	if (error) {
		return error;
	}
	memcpy(hdr, b, SECTOR);
	if (memcmp(hdr, "EFI PART", 8) != 0) {
		printf("VINCE MMC: no GPT\n");
		return ENXIO;
	}
	uint64_t entry_lba;
	uint32_t hsz, hcrc, nent, esz, ecrc;
	memcpy(&hsz, hdr + 12, 4);
	memcpy(&hcrc, hdr + 16, 4);
	memcpy(&entry_lba, hdr + 72, 8);
	memcpy(&nent, hdr + 80, 4);
	memcpy(&esz, hdr + 84, 4);
	memcpy(&ecrc, hdr + 88, 4);
	if (hsz < 92 || hsz > SECTOR || esz != 128 || nent == 0 || nent * esz > MAX_SECTORS * SECTOR) {
		printf("VINCE MMC: unsupported GPT (header %u, entries %u x %u)\n", hsz, nent, esz);
		return ENXIO;
	}
	memset(hdr + 16, 0, 4);
	if (crc32_le(hdr, hsz) != hcrc) {
		printf("VINCE MMC: GPT header CRC mismatch\n");
		return EIO;
	}
	error = mmc_read_sectors(entry_lba, (nent * esz + SECTOR - 1) / SECTOR);
	if (error) {
		return error;
	}
	if (crc32_le(b, nent * esz) != ecrc) {
		printf("VINCE MMC: GPT entry CRC mismatch\n");
		return EIO;
	}
	for (uint32_t i = 0; i < nent; i++) {
		const uint8_t *e = b + i * esz;
		char name[37];
		unsigned c;
		for (c = 0; c < 36; c++) {
			uint16_t ch = (uint16_t)(e[56 + 2 * c] | e[57 + 2 * c] << 8);
			if (ch == 0 || ch > 0x7f) {
				break;
			}
			name[c] = (char)ch;
		}
		name[c] = 0;
		if (strcmp(name, want) != 0) {
			continue;
		}
		uint64_t first, last;
		memcpy(&first, e + 32, 8);
		memcpy(&last, e + 40, 8);
		if (last < first) {
			return ENXIO;
		}
		vm.first = first;
		vm.nsect = last - first + 1;
		return 0;
	}
	printf("VINCE MMC: no GPT partition named \"%s\"\n", want);
	return ENOENT;
}

/* What the partition holds, for the log: the superblock magics at offset 1024 (HFS+, ext4, F2FS). */
static const char *
mmc_fs_signature(void)
{
	if (mmc_read_sectors(vm.first, 4)) {
		return "unreadable";
	}
	const uint8_t *p = (const uint8_t *)vince_mmc_bounce + 1024;
	if ((p[0] == 'H' && p[1] == '+') || (p[0] == 'H' && p[1] == 'X')) {
		return "HFS+";
	}
	if (p[0x38] == 0x53 && p[0x39] == 0xef) {
		return "ext4";
	}
	if (p[0] == 0x10 && p[1] == 0x20 && p[2] == 0xf5 && p[3] == 0xf2) {
		return "F2FS";
	}
	return "unknown";
}


#define DAISY_VAR_LBA    0x2000000ULL /* 16 GiB offset inside userdata, well past OS & SystemOS */
#define DAISY_VAR_NSECT  0x0300000ULL /* 1536 MiB (3145728 * 512B sectors) */

static int
mmc_write_sectors_abs(uint64_t lba, uint32_t n)
{
	/* Hard safety fence: allow writes ONLY to DAISY_VAR window (+1 selftest sector) */
	if (n == 0 || n > MAX_SECTORS || lba < DAISY_VAR_LBA ||
	    lba + n > DAISY_VAR_LBA + DAISY_VAR_NSECT + 1 ||
	    lba < vm.first || lba + n > vm.first + vm.nsect || lba + n > UINT32_MAX) {
		printf("DAISY VAR MMC: refused out-of-bounds write lba=0x%llx n=%u\n", lba, n);
		return EIO;
	}
	uint32_t xm = XM_BLKCNT | (n > 1 ? XM_MULTI | XM_ACMD12 : 0);
	int error = mmc_cmd(n > 1 ? 25 : 24, (uint32_t)lba, F_R1 | C_DATA, xm, n);
	if (!error && (vm.resp & R1_ERR)) {
		vm.err = vm.resp;
		error = EIO;
	}
	const uint32_t *w = vince_mmc_bounce;
	for (uint32_t b = 0; !error && b < n; b++) {
		error = wait_int(INT_WRREADY, 1000);
		for (uint32_t i = 0; !error && i < SECTOR / 4; i++) {
			hc_wr(BUF, *w++);
		}
	}
	if (!error) {
		error = wait_int(INT_XFER, 5000);
	}
	if (error) {
		printf("DAISY VAR MMC: write lba=0x%llx n=%u failed err=%d sts=0x%08x\n", lba, n, error, vm.err);
		recover();
	}
	return error;
}

static int
daisy_var_write_selftest(void)
{
	uint64_t test_lba = DAISY_VAR_LBA + DAISY_VAR_NSECT;
	if (test_lba < vm.first || test_lba + 1 > vm.first + vm.nsect) {
		printf("DAISY VAR MMC: selftest lba 0x%llx outside userdata\n", test_lba);
		return ENOSPC;
	}
	static uint32_t saved[SECTOR / 4];
	if (mmc_read_sectors(test_lba, 1)) {
		return EIO;
	}
	memcpy(saved, vince_mmc_bounce, SECTOR);
	for (uint32_t i = 0; i < SECTOR / 4; i++) {
		vince_mmc_bounce[i] = 0x44414953u ^ (i * 0x9e3779b9u);
	}
	int err = mmc_write_sectors_abs(test_lba, 1);
	if (!err) {
		err = mmc_read_sectors(test_lba, 1);
	}
	for (uint32_t i = 0; !err && i < SECTOR / 4; i++) {
		if (vince_mmc_bounce[i] != (0x44414953u ^ (i * 0x9e3779b9u))) {
			printf("DAISY VAR MMC: selftest mismatch word %u = 0x%08x\n", i, vince_mmc_bounce[i]);
			err = EIO;
		}
	}
	memcpy(vince_mmc_bounce, saved, SECTOR);
	if (mmc_write_sectors_abs(test_lba, 1) && !err) {
		err = EIO;
	}
	printf("DAISY VAR MMC: write self-test at LBA 0x%llx: %s\n", test_lba, err ? "FAILED" : "ok");
	return err;
}

int daisy_mmc_var_ready(void);
int daisy_mmc_var_read_raw(uint64_t rel_lba, void *buf, uint32_t nsect);
int daisy_mmc_var_write_raw(uint64_t rel_lba, const void *buf, uint32_t nsect);

int
daisy_mmc_var_ready(void)
{
	return (vm.ready && vm.var_rw) ? 1 : 0;
}

int
daisy_mmc_var_read_raw(uint64_t rel_lba, void *buf, uint32_t nsect)
{
	if (!vm.ready || !vm.var_rw || rel_lba + nsect > DAISY_VAR_NSECT) {
		return EIO;
	}
	int err = 0;
	uint8_t *dst = (uint8_t *)buf;
	lck_mtx_lock(&vince_mmc_lock);
	for (uint32_t done = 0; done < nsect;) {
		uint32_t n = MIN(nsect - done, (uint32_t)MAX_SECTORS);
		err = mmc_read_sectors(DAISY_VAR_LBA + rel_lba + done, n);
		if (err) { break; }
		memcpy(dst + (size_t)done * SECTOR, vince_mmc_bounce, (size_t)n * SECTOR);
		done += n;
	}
	lck_mtx_unlock(&vince_mmc_lock);
	return err;
}

int
daisy_mmc_var_write_raw(uint64_t rel_lba, const void *buf, uint32_t nsect)
{
	if (!vm.ready || !vm.var_rw || rel_lba + nsect > DAISY_VAR_NSECT) {
		return EIO;
	}
	int err = 0;
	const uint8_t *src = (const uint8_t *)buf;
	lck_mtx_lock(&vince_mmc_lock);
	for (uint32_t done = 0; done < nsect;) {
		uint32_t n = MIN(nsect - done, (uint32_t)MAX_SECTORS);
		memcpy(vince_mmc_bounce, src + (size_t)done * SECTOR, (size_t)n * SECTOR);
		err = mmc_write_sectors_abs(DAISY_VAR_LBA + rel_lba + done, n);
		if (err) { break; }
		done += n;
	}
	lck_mtx_unlock(&vince_mmc_lock);
	return err;
}

static void
daisy_touch_i2c_probe(void)
{
	vm_offset_t tlmm = ml_io_map(0x01000000u, 0x56000u);
	vm_offset_t gcc = ml_io_map(0x01804000u, 0x1000u);
	vm_offset_t qup = ml_io_map(0x078b7000u, 0x1000u);
	if (!tlmm || !gcc || !qup) {
		printf("DAISY TOUCH PROBE: map failed\n");
		return;
	}
	/* Configure GPIO 10 (SDA), 11 (SCL) -> func 2 (blsp_i2c3); GPIO 65 (INT) input PU; GPIO 64 (RST) out high */
	const uint32_t pins_cfg[4][2] = {
		{ 10u * 0x1000u, (2u << 2) },
		{ 11u * 0x1000u, (2u << 2) },
		{ 65u * 0x1000u, 3u },
		{ 64u * 0x1000u, 3u | (3u << 6) | 0x200u },
	};
	*(volatile uint32_t *)(tlmm + 64u * 0x1000u + 4u) |= 2u; /* RST high */
	__asm__ volatile("dsb osh" ::: "memory");
	for (int i = 0; i < 4; i++) {
		uint32_t cur = *(volatile uint32_t *)(tlmm + pins_cfg[i][0]) & ~0x3ffu;
		*(volatile uint32_t *)(tlmm + pins_cfg[i][0]) = cur | pins_cfg[i][1];
	}
	__asm__ volatile("dsb osh" ::: "memory");
	delay(20000); /* 20ms */

	/* Enable blsp1_qup3_i2c_apps clock */
	if (*(volatile uint32_t *)(gcc + 0x20u) & 0x80000000u) {
		*(volatile uint32_t *)(gcc + 0x04u) = 0;
		*(volatile uint32_t *)(gcc + 0x00u) |= 1u;
		for (int t = 0; t < 1000 && (*(volatile uint32_t *)(gcc + 0x00u) & 1u); t++) { delay(1); }
		*(volatile uint32_t *)(gcc + 0x20u) |= 1u;
		for (int t = 0; t < 1000 && (*(volatile uint32_t *)(gcc + 0x20u) & 0x80000000u); t++) { delay(1); }
	}
	if (*(volatile uint32_t *)(gcc + 0x20u) & 0x80000000u) {
		printf("DAISY TOUCH PROBE: QUP3 clock stuck cbcr=0x%08x\n", *(volatile uint32_t *)(gcc + 0x20u));
		return;
	}
	const uint8_t addrs[4] = { 0x38u, 0x14u, 0x5du, 0x20u };
	const char *anames[4] = { "FocalTech(0x38)", "Goodix(0x14)", "Goodix(0x5d)", "Synaptics(0x20)" };
	for (int a = 0; a < 4; a++) {
		*(volatile uint32_t *)(qup + 0x00cu) = 1u; /* SW_RESET */
		for (int t = 0; t < 500; t++) {
			uint32_t s = *(volatile uint32_t *)(qup + 0x004u);
			if ((s & 4u) && (s & 3u) == 0) { break; }
			delay(1);
		}
		*(volatile uint32_t *)(qup + 0x000u) = (2u << 8) | 15u; /* CFG_I2C */
		for (int t = 0; t < 500 && !(*(volatile uint32_t *)(qup + 0x004u) & 0x10u); t++) { delay(1); }
		*(volatile uint32_t *)(qup + 0x100u) = 0;
		*(volatile uint32_t *)(qup + 0x150u) = 2;
		*(volatile uint32_t *)(qup + 0x200u) = 0;
		*(volatile uint32_t *)(qup + 0x208u) = 1;
		*(volatile uint32_t *)(qup + 0x008u) = 0xc000u;
		*(volatile uint32_t *)(qup + 0x004u) = 1u; /* RUN */
		delay(5);
		*(volatile uint32_t *)(qup + 0x400u) = 0x35du; /* 100 KHz */
		*(volatile uint32_t *)(qup + 0x004u) = 3u; /* PAUSE */
		delay(5);
		uint32_t addr8 = ((uint32_t)addrs[a] << 1) | 1u;
		*(volatile uint32_t *)(qup + 0x110u) = ((0x400u | 1u) << 16) | 0x100u | addr8;
		*(volatile uint32_t *)(qup + 0x004u) = 1u; /* RUN */
		int rc = -4;
		uint8_t val = 0;
		for (int t = 0; t < 5000; t++) {
			uint32_t be = *(volatile uint32_t *)(qup + 0x404u) & 0x38000fcu;
			uint32_t qe = *(volatile uint32_t *)(qup + 0x01cu) & 0x7cu;
			if (be || qe) {
				if (qe) *(volatile uint32_t *)(qup + 0x01cu) = qe;
				if (be) *(volatile uint32_t *)(qup + 0x404u) = be;
				*(volatile uint32_t *)(qup + 0x004u) = 0;
				rc = (be & 8u) ? -2 : -3;
				break;
			}
			if (*(volatile uint32_t *)(qup + 0x018u) & 0x20u) {
				val = (uint8_t)(*(volatile uint32_t *)(qup + 0x218u));
				rc = 0;
				break;
			}
			delay(2);
		}
		printf("DAISY TOUCH PROBE: %s -> %s (rc=%d byte=0x%02x)\n",
		    anames[a], rc == 0 ? "ACK!" : (rc == -2 ? "NACK" : "ERR/TO"), rc, val);
	}
}

static int
vince_mmc_open(dev_t dev, int flags, __unused int devtype, __unused struct proc *p)
{
	if (!vm.ready) {
		return ENXIO;
	}
	bool is_var = (minor(dev) == 1);
	if (is_var && !vm.var_rw) {
		return ENXIO;
	}
	return ((flags & FWRITE) && !is_var) ? EROFS : 0;
}

static int
vince_mmc_close(__unused dev_t dev, __unused int flags, __unused int devtype, __unused struct proc *p)
{
	return 0;
}

static void
vince_mmc_strategy(buf_t bp)
{
	int error = 0;
	caddr_t vaddr = NULL;
	bool is_var = (minor(buf_device(bp)) == 1);
	bool reading = (buf_flags(bp) & B_READ) != 0;
	uint64_t base_lba = is_var ? DAISY_VAR_LBA : vm.first;
	uint64_t nsect = is_var ? DAISY_VAR_NSECT : vm.nsect;
	uint64_t off = (uint64_t)buf_blkno(bp) * vm.secsize;
	uint32_t count = buf_count(bp);
	uint64_t part_bytes = nsect * SECTOR;

	buf_setresid(bp, count);
	if (!reading && (!is_var || !vm.var_rw)) {
		error = EROFS;
		goto done;
	}
	if (off > part_bytes || count > part_bytes - off) {
		error = EINVAL;
		goto done;
	}
	if (count == 0) {
		goto done;
	}
	if (buf_map(bp, &vaddr)) {
		error = EIO;
		goto done;
	}

	lck_mtx_lock(&vince_mmc_lock);
	for (uint32_t done = 0; done < count;) {
		uint64_t pos = off + done;
		uint32_t skip = (uint32_t)(pos % SECTOR);
		uint32_t want = MIN(count - done, MAX_SECTORS * SECTOR - skip);
		uint32_t n = (skip + want + SECTOR - 1) / SECTOR;
		if (reading) {
			error = mmc_read_sectors(base_lba + pos / SECTOR, n);
			if (error) {
				break;
			}
			memcpy(vaddr + done, (const uint8_t *)vince_mmc_bounce + skip, want);
		} else {
			if (skip || (want % SECTOR)) {
				error = mmc_read_sectors(base_lba + pos / SECTOR, n);
				if (error) {
					break;
				}
			}
			memcpy((uint8_t *)vince_mmc_bounce + skip, vaddr + done, want);
			error = mmc_write_sectors_abs(base_lba + pos / SECTOR, n);
			if (error) {
				break;
			}
		}
		done += want;
		buf_setresid(bp, count - done);
	}
	lck_mtx_unlock(&vince_mmc_lock);
	buf_unmap(bp);

done:
	if (error) {
		buf_seterror(bp, error);
	}
	buf_biodone(bp);
}

static int
vince_mmc_ioctl(dev_t dev, u_long cmd, caddr_t data, __unused int flag,
    __unused struct proc *p, int is_char)
{
	uint32_t *f = (uint32_t *)data;
	uint64_t *o = (uint64_t *)data;

	switch (cmd) {
	case DKIOCGETBLOCKSIZE:
		*f = vm.secsize;
		return 0;
	case DKIOCSETBLOCKSIZE:
		if (is_char) {
			return ENODEV;
		}
		if (*f < DEV_BSIZE || *f > 4096 || (*f & (*f - 1))) {
			return EINVAL;
		}
		vm.secsize = *f;
		return 0;
	case DKIOCGETPHYSICALBLOCKSIZE:
		*f = SECTOR;
		return 0;
	case DKIOCGETBLOCKCOUNT:
		*o = ((minor(dev) == 1) ? DAISY_VAR_NSECT : vm.nsect) * SECTOR / vm.secsize;
		return 0;
	case DKIOCISWRITABLE:
		*f = (minor(dev) == 1 && vm.var_rw) ? 1 : 0;
		return 0;
	case DKIOCSYNCHRONIZE:
		return 0;
	case DKIOCGETMAXBLOCKCOUNTREAD:
		*o = MAX_IO / vm.secsize;
		return 0;
	case DKIOCGETMAXBLOCKCOUNTWRITE:
		*o = (minor(dev) == 1 && vm.var_rw) ? (MAX_IO / vm.secsize) : 0;
		return 0;
	case DKIOCGETMAXSEGMENTCOUNTREAD:
	case DKIOCGETMAXSEGMENTCOUNTWRITE:
		*o = 1;
		return 0;
	default:
		return ENOTTY;
	}
}

static int
vince_mmc_bioctl(dev_t dev, u_long cmd, caddr_t data, int flag, struct proc *p)
{
	return vince_mmc_ioctl(dev, cmd, data, flag, p, 0);
}

static int
vince_mmc_cioctl(dev_t dev, u_long cmd, caddr_t data, int flag, struct proc *p)
{
	return vince_mmc_ioctl(dev, cmd, data, flag, p, 1);
}

static int
vince_mmc_psize(dev_t dev)
{
	uint64_t n = (minor(dev) == 1) ? DAISY_VAR_NSECT : vm.nsect;
	return vm.ready ? (int)MIN(n * SECTOR / vm.secsize, INT_MAX) : -1;
}

static int
vince_mmc_read(dev_t dev, struct uio *uio, __unused int ioflag)
{
	return physio(vince_mmc_strategy, NULL, dev, B_READ, minphys, uio, (int)vm.secsize);
}

static int
vince_mmc_write(dev_t dev, struct uio *uio, __unused int ioflag)
{
	if (minor(dev) != 1 || !vm.var_rw) {
		return EROFS;
	}
	return physio(vince_mmc_strategy, NULL, dev, B_WRITE, minphys, uio, (int)vm.secsize);
}

static const struct bdevsw vince_mmc_bdevsw = {
	.d_open     = vince_mmc_open,
	.d_close    = vince_mmc_close,
	.d_strategy = vince_mmc_strategy,
	.d_ioctl    = vince_mmc_bioctl,
	.d_dump     = eno_dump,
	.d_psize    = vince_mmc_psize,
	.d_type     = D_DISK,
};

static const struct cdevsw vince_mmc_cdevsw = {
	.d_open       = vince_mmc_open,
	.d_close      = vince_mmc_close,
	.d_read       = vince_mmc_read,
	.d_write      = vince_mmc_write,
	.d_ioctl      = vince_mmc_cioctl,
	.d_stop       = eno_stop,
	.d_reset      = eno_reset,
	.d_ttys       = NULL,
	.d_select     = eno_select,
	.d_mmap       = eno_mmap,
	.d_strategy   = eno_strat,
	.d_reserved_1 = eno_getc,
	.d_reserved_2 = eno_putc,
	.d_type       = D_DISK,
};


static void
daisy_pmic_probe(void)
{
	vm_offset_t spmi_core = ml_io_map(0x0200f000u, 0x1000);
	vm_offset_t spmi_cnfg = ml_io_map(0x0200a000u, 0x1000);
	if (!spmi_core || !spmi_cnfg) {
		return;
	}
	uint32_t arb = *(volatile uint32_t *)spmi_core;
	const uint16_t ppids[4] = { 0x120u, 0x117u, 0x11au, 0x008u }; /* PM8953 S5(VDD_APC), S2, S3, PON */
	const char *names[4] = { "S5(VDD_APC)", "S2", "S3", "PON" };
	for (int k = 0; k < 4; k++) {
		uint32_t found = 0xffffu;
		for (uint32_t apid = 0; apid < 256; apid++) {
			uint32_t m = *(volatile uint32_t *)(spmi_core + 0x800u + 4u * apid);
			if (m && ((m >> 8) & 0xfffu) == ppids[k]) {
				found = apid;
				break;
			}
		}
		if (found == 0xffffu) {
			printf("DAISY PMIC: %s ppid=%#x not found (arb=%#x)\n", names[k], ppids[k], arb);
			continue;
		}
		uint32_t owner = *(volatile uint32_t *)(spmi_cnfg + 0x700u + 4u * found) & 7u;
		vm_offset_t obs = ml_io_map(0x02c00000u + 0x8000u * found, 0x1000);
		if (!obs) {
			continue;
		}
		uint8_t regs[3] = {0, 0, 0};
		const uint8_t offs[3] = { 0x40u, 0x41u, 0x46u };
		for (int r = 0; r < 3; r++) {
			*(volatile uint32_t *)obs = (1u << 27) | ((uint32_t)offs[r] << 4);
			__asm__ volatile("dsb osh" ::: "memory");
			for (int t = 0; t < 500; t++) {
				uint32_t st = *(volatile uint32_t *)(obs + 0x08u);
				if (st & 0x0eu) { break; }
				if (st & 1u) { regs[r] = (uint8_t)(*(volatile uint32_t *)(obs + 0x18u)); break; }
				delay(1);
			}
		}
		uint32_t mv = (uint32_t)regs[0] | ((uint32_t)regs[1] << 8);
		printf("DAISY PMIC: %s ppid=%#x apid=%u owner=EE%u vctl=0x%02x,0x%02x (%u mV?) en=0x%02x\n",
		    names[k], ppids[k], found, owner, regs[0], regs[1], mv, regs[2]);
	}
}

static bool
daisy_lock_pll(vm_offset_t pll, uint32_t l_val, const char *tag)
{
	*(volatile uint32_t *)(pll + 0x20u) = 0x200D4828u;
	*(volatile uint32_t *)(pll + 0x24u) = 0x00000006u;
	*(volatile uint32_t *)(pll + 0x30u) = 0x1C000000u;
	*(volatile uint32_t *)(pll + 0x34u) = 0x00004000u;
	*(volatile uint32_t *)(pll + 0x18u) = 0x00000109u;
	*(volatile uint32_t *)(pll + 0x08u) = l_val;
	*(volatile uint32_t *)(pll + 0x00u) = 0x2u;
	__asm__ volatile("dsb sy" ::: "memory");
	delay(10);
	*(volatile uint32_t *)(pll + 0x00u) = 0x6u;
	__asm__ volatile("dsb sy" ::: "memory");
	int timeout = 10000;
	while (((*(volatile uint32_t *)(pll + 0x00u)) & (1u << 31)) == 0 && timeout--) {
		delay(1);
	}
	if (timeout <= 0) {
		printf("DAISY OC: %s PLL lock failed mode=0x%x\n", tag, *(volatile uint32_t *)(pll + 0x00u));
		return false;
	}
	*(volatile uint32_t *)(pll + 0x00u) = 0x7u;
	__asm__ volatile("dsb sy" ::: "memory");
	return true;
}

static void
daisy_oc_init(void)
{
	uint32_t oc_mhz = 0;
	PE_parse_boot_argn("daisyoc", &oc_mhz, sizeof(oc_mhz));
	if (oc_mhz <= 800u) {
		return;
	}
	/* 1. Find PM8953 S5 (VDD_APC, ppid=0x120, owner=EE0) and boost to 1000 mV (0xc8) */
	vm_offset_t spmi_core = ml_io_map(0x0200f000u, 0x1000);
	if (!spmi_core) { return; }
	uint32_t s5_apid = 0xffffu;
	for (uint32_t apid = 0; apid < 256; apid++) {
		uint32_t m = *(volatile uint32_t *)(spmi_core + 0x800u + 4u * apid);
		if (m && ((m >> 8) & 0xfffu) == 0x120u) { s5_apid = apid; break; }
	}
	if (s5_apid == 0xffffu) {
		printf("DAISY OC: S5 not found\n");
		return;
	}
	uint8_t want_step = (oc_mhz >= 2000u) ? 0xd1 : (oc_mhz >= 1800u) ? 0xcd : (oc_mhz >= 1500u) ? 0xc8 : 0xbe; /* 1045/1025/1000/950 mV */
	vm_offset_t ch  = ml_io_map(0x02400000u + 0x8000u * s5_apid, 0x1000);
	vm_offset_t obs = ml_io_map(0x02c00000u + 0x8000u * s5_apid, 0x1000);
	if (!ch || !obs) { return; }

	printf("DAISY OC: boosting S5(apid=%u) to step=0x%02x (%u mV)...\n", s5_apid, want_step, (unsigned)want_step * 5u);
	*(volatile uint32_t *)(ch + 0x10u) = want_step;
	__asm__ volatile("dsb osh" ::: "memory");
	*(volatile uint32_t *)(ch + 0x00u) = (0u << 27) | (0x41u << 4);
	__asm__ volatile("dsb osh" ::: "memory");
	uint32_t wst = 0;
	for (int t = 0; t < 1000; t++) {
		wst = *(volatile uint32_t *)(ch + 0x08u);
		if (wst & 0x0fu) { break; }
		delay(1);
	}
	delay(2000);
	*(volatile uint32_t *)(obs + 0x00u) = (1u << 27) | (0x41u << 4);
	__asm__ volatile("dsb osh" ::: "memory");
	uint8_t got_step = 0;
	for (int t = 0; t < 1000; t++) {
		uint32_t rst = *(volatile uint32_t *)(obs + 0x08u);
		if (rst & 0x0eu) { break; }
		if (rst & 1u) { got_step = (uint8_t)(*(volatile uint32_t *)(obs + 0x18u)); break; }
		delay(1);
	}
	printf("DAISY OC: S5 wst=0x%x readback=0x%02x (%u mV)\n", wst, got_step, (unsigned)got_step * 5u);
	if (got_step < want_step) {
		printf("DAISY OC: S5 boost did not take effect, staying at 800 MHz\n");
		return;
	}

	uint32_t l_val = (oc_mhz == 1036u) ? 54u : (oc_mhz == 1190u) ? 62u :
	                 (oc_mhz == 1401u) ? 73u : (oc_mhz == 1689u) ? 88u :
	                 (oc_mhz == 1804u) ? 94u : (oc_mhz == 2016u) ? 105u : 73u;

	/* 2. Lock Cluster 0 PLL (0x0b116000) and switch Cluster 0 RCG (0x0b111050) */
	vm_offset_t c0 = ml_io_map(0x0b111000u, 0x1000);
	vm_offset_t p0 = ml_io_map(0x0b116000u, 0x1000);
	if (c0 && p0 && daisy_lock_pll(p0, l_val, "c0")) {
		*(volatile uint32_t *)(c0 + 0x54u) = 0x501u;
		__asm__ volatile("dsb sy" ::: "memory");
		*(volatile uint32_t *)(c0 + 0x50u) |= 1u;
		__asm__ volatile("dsb sy" ::: "memory");
		for (int t = 0; t < 1000 && (*(volatile uint32_t *)(c0 + 0x50u) & 1u); t++) { delay(1); }
		printf("DAISY OC: Cluster 0 switched to %u MHz (L=%u, cfg0=0x%x)\n", oc_mhz, l_val, *(volatile uint32_t *)(c0 + 0x54u));
	}

	/* 3. Lock Cluster 1 PLL (0x0b016000) and switch Cluster 1 RCG (0x0b011050) */
	vm_offset_t c1 = ml_io_map(0x0b011000u, 0x1000);
	vm_offset_t p1 = ml_io_map(0x0b016000u, 0x1000);
	if (c1 && p1 && daisy_lock_pll(p1, l_val, "c1")) {
		*(volatile uint32_t *)(c1 + 0x54u) = 0x501u;
		__asm__ volatile("dsb sy" ::: "memory");
		*(volatile uint32_t *)(c1 + 0x50u) |= 1u;
		__asm__ volatile("dsb sy" ::: "memory");
		for (int t = 0; t < 1000 && (*(volatile uint32_t *)(c1 + 0x50u) & 1u); t++) { delay(1); }
		printf("DAISY OC: Cluster 1 switched to %u MHz (L=%u, cfg1=0x%x)\n", oc_mhz, l_val, *(volatile uint32_t *)(c1 + 0x54u));
	}
}

void daisy_wled_set(int on);
static vm_offset_t daisy_wled_ch = 0;
static bool daisy_wled_probed = false;

void
daisy_wled_set(int on)
{
	if (!daisy_wled_probed) {
		daisy_wled_probed = true;
		vm_offset_t spmi_core = ml_io_map(0x0200f000u, 0x1000);
		if (spmi_core) {
			for (uint32_t apid = 0; apid < 256; apid++) {
				uint32_t m = *(volatile uint32_t *)(spmi_core + 0x800u + 4u * apid);
				if (m && ((m >> 8) & 0xfffu) == 0x3d8u) {
					daisy_wled_ch = ml_io_map(0x02400000u + 0x8000u * apid, 0x1000);
					printf("DAISY WLED: PMI8950 WLED_CTRL ppid=0x3d8 apid=%u ready\n", apid);
					break;
				}
			}
		}
	}
	if (!daisy_wled_ch) { return; }
	*(volatile uint32_t *)(daisy_wled_ch + 0x10u) = on ? 0x80u : 0x00u;
	__asm__ volatile("dsb osh" ::: "memory");
	*(volatile uint32_t *)(daisy_wled_ch + 0x00u) = (0u << 27) | (0x46u << 4);
	__asm__ volatile("dsb osh" ::: "memory");
	for (int t = 0; t < 500; t++) {
		if (*(volatile uint32_t *)(daisy_wled_ch + 0x08u) & 0x0fu) { break; }
		delay(1);
	}
}

static int
vince_mmc_init(void)
{
	char want[64] = "userdata";
	int error;

	PE_parse_boot_argn("mmcroot", want, sizeof(want));
	extern void daisy_ramoops_init(void);
	daisy_ramoops_init();
	{
		extern volatile uint32_t armcpu_smp_running, armcpu_cpu_init_completed;
		extern volatile uint32_t armcpu_smp_step[8], armcpu_smp_fail[8];
		extern volatile int32_t armcpu_smp_psci_rc[8];
		extern volatile uint32_t daisy_clk_target_mhz, daisy_clk_cfg0_before, daisy_clk_cfg1_before, daisy_clk_cfg0_after, daisy_clk_cfg1_after;
		printf("DAISY SMP: running=%u edge=%u step=[%u,%u,%u,%u,%u,%u,%u,%u] fail=[%u,%u,%u,%u,%u,%u,%u,%u] psci=[%d,%d,%d,%d,%d,%d,%d,%d]\n",
		    armcpu_smp_running, armcpu_cpu_init_completed,
		    armcpu_smp_step[0], armcpu_smp_step[1], armcpu_smp_step[2], armcpu_smp_step[3],
		    armcpu_smp_step[4], armcpu_smp_step[5], armcpu_smp_step[6], armcpu_smp_step[7],
		    armcpu_smp_fail[0], armcpu_smp_fail[1], armcpu_smp_fail[2], armcpu_smp_fail[3],
		    armcpu_smp_fail[4], armcpu_smp_fail[5], armcpu_smp_fail[6], armcpu_smp_fail[7],
		    armcpu_smp_psci_rc[0], armcpu_smp_psci_rc[1], armcpu_smp_psci_rc[2], armcpu_smp_psci_rc[3],
		    armcpu_smp_psci_rc[4], armcpu_smp_psci_rc[5], armcpu_smp_psci_rc[6], armcpu_smp_psci_rc[7]);
		daisy_pmic_probe();
		daisy_oc_init();
		printf("DAISY CLK: target=%u c0=%#x->%#x c1=%#x->%#x\n",
		    daisy_clk_target_mhz, daisy_clk_cfg0_before, daisy_clk_cfg0_after, daisy_clk_cfg1_before, daisy_clk_cfg1_after);
	}
	printf("DAISY MMC: probing SDCC1 (want=%s)...\n", want);
	vm.base = ml_io_map(SDCC1_PHYS, 0x1000);
	vm.gcc = ml_io_map(GCC_SDCC1_PHYS, 0x1000);
	vm.secsize = DEV_BSIZE;

	lck_mtx_lock(&vince_mmc_lock);
	/* Enable GCC SDCC1 AHB (+0x1c) and APPS (+0x18) clocks before touching SDCC1 MMIO */
	volatile uint32_t *apps_cbcr = (volatile uint32_t *)(vm.gcc + 0x18);
	volatile uint32_t *ahb_cbcr  = (volatile uint32_t *)(vm.gcc + 0x1c);
	printf("DAISY MMC: pre-clk AHB=0x%08x APPS=0x%08x\n", *ahb_cbcr, *apps_cbcr);
	*ahb_cbcr |= 1u;
	(void)mmc_poll(ahb_cbcr, 1u << 31, 0, 10);
	*apps_cbcr |= 1u;
	(void)mmc_poll(apps_cbcr, 1u << 31, 0, 10);
	printf("DAISY MMC: post-clk AHB=0x%08x APPS=0x%08x\n", *ahb_cbcr, *apps_cbcr);
	uint32_t lk_cmd = (hc_rd(XFER) >> 24) & 0x3f;
	printf("DAISY MMC: SDCC1 alive, last CMD%u, running mmc_card_init()...\n", lk_cmd);
	error = mmc_card_init();
	if (!error) {
		error = mmc_find_partition(want);
	}
	const char *fs = error ? "" : mmc_fs_signature();
	lck_mtx_unlock(&vince_mmc_lock);
	if (error) {
		printf("VINCE MMC: eMMC root unavailable: %d (LK's last command CMD%u)\n", error, lk_cmd);
		return error;
	}

	vm.bmajor = bdevsw_add(-1, &vince_mmc_bdevsw);
	if (vm.bmajor < 0) {
		return ENXIO;
	}
	vm.cmajor = cdevsw_add_with_bdev(-1, &vince_mmc_cdevsw, vm.bmajor);
	if (vm.cmajor < 0) {
		return ENXIO;
	}
	vm.bdev = makedev(vm.bmajor, 0);
	devfs_make_node(vm.bdev, DEVFS_BLOCK, UID_ROOT, GID_OPERATOR, 0640, "mmcroot0");
	devfs_make_node(makedev(vm.cmajor, 0), DEVFS_CHAR, UID_ROOT, GID_OPERATOR, 0640, "rmmcroot0");
	lck_mtx_lock(&vince_mmc_lock);
	if (daisy_var_write_selftest() == 0) {
		vm.var_rw = true;
	}
	lck_mtx_unlock(&vince_mmc_lock);
	if (vm.var_rw) {
		devfs_make_node(makedev(vm.bmajor, 1), DEVFS_BLOCK, UID_ROOT, GID_OPERATOR, 0640, "daisyvar0");
		devfs_make_node(makedev(vm.cmajor, 1), DEVFS_CHAR, UID_ROOT, GID_OPERATOR, 0640, "rdaisyvar0");
		printf("DAISY VAR MMC: registered /dev/daisyvar0 (LBA 0x%llx, 1536 MiB, read-write)\n", DAISY_VAR_LBA);
	}
	extern void daisy_input_start(void);
	daisy_input_start();
	vm.ready = true;
	printf("VINCE MMC: \"%s\" at sector 0x%llx, %llu MiB, %s, read-only (8-bit HS 50 MHz, PIO)\n",
	    want, vm.first, vm.nsect * SECTOR >> 20, fs);
	return 0;
}

/* Root device for rd=mmcroot0, and the mmcprobe=1 check (IOFindBSDRoot). */
int vince_mmc_rootdev(dev_t *dev);

int
vince_mmc_rootdev(dev_t *dev)
{
	if (!vm.ready) {
		int error = vince_mmc_init();
		if (error) {
			return error;
		}
	}
	*dev = vm.bdev;
	return 0;
}

int daisy_mmc_open_window(const char *window_name, uint64_t *out_lba, uint64_t *out_sectors);
int daisy_mmc_read_raw(uint64_t abs_lba, uint32_t count, void *dst);

int
daisy_mmc_open_window(const char *window_name, uint64_t *out_lba, uint64_t *out_sectors)
{
	if (!window_name || !out_lba || !out_sectors) {
		return EINVAL;
	}
	if (!vm.ready) {
		int err = vince_mmc_init();
		if (err) {
			return err;
		}
	}
	lck_mtx_lock(&vince_mmc_lock);
	int err = mmc_read_sectors(vm.first, 8);
	if (err) {
		lck_mtx_unlock(&vince_mmc_lock);
		printf("DAISY MMC: failed to read SHNGROOT header: %d\n", err);
		return err;
	}
	const uint8_t *hdr = (const uint8_t *)vince_mmc_bounce;
	if (memcmp(hdr, "SHNGROOT", 8) != 0) {
		lck_mtx_unlock(&vince_mmc_lock);
		printf("DAISY MMC: no SHNGROOT header on userdata (magic=%02x%02x%02x%02x)\n",
		    hdr[0], hdr[1], hdr[2], hdr[3]);
		return ENOENT;
	}
	uint32_t count = 0;
	memcpy(&count, hdr + 12, 4);
	if (count > 8) {
		count = 8;
	}
	for (uint32_t i = 0; i < count; i++) {
		const uint8_t *row = hdr + 24 + 128 * i;
		if (strncmp((const char *)row, window_name, 32) == 0) {
			uint64_t off = 0, sz = 0;
			memcpy(&off, row + 32, 8);
			memcpy(&sz, row + 40, 8);
			if ((off % SECTOR) != 0 || (sz % SECTOR) != 0 || sz == 0) {
				lck_mtx_unlock(&vince_mmc_lock);
				return EINVAL;
			}
			*out_lba = vm.first + (off / SECTOR);
			*out_sectors = sz / SECTOR;
			lck_mtx_unlock(&vince_mmc_lock);
			printf("DAISY MMC: window \"%s\" at LBA 0x%llx (%llu MiB)\n",
			    window_name, *out_lba, sz >> 20);
			return 0;
		}
	}
	lck_mtx_unlock(&vince_mmc_lock);
	printf("DAISY MMC: window \"%s\" not found in SHNGROOT\n", window_name);
	return ENOENT;
}

int
daisy_mmc_read_raw(uint64_t abs_lba, uint32_t count, void *dst)
{
	uint8_t *out = (uint8_t *)dst;
	uint32_t done = 0;

	if (!vm.ready || !dst) {
		return ENXIO;
	}
	lck_mtx_lock(&vince_mmc_lock);
	while (done < count) {
		uint32_t chunk = count - done;
		if (chunk > MAX_SECTORS) {
			chunk = MAX_SECTORS;
		}
		int err = mmc_read_sectors(abs_lba + done, chunk);
		if (err) {
			lck_mtx_unlock(&vince_mmc_lock);
			return err;
		}
		memcpy(out + (size_t)done * SECTOR, vince_mmc_bounce, (size_t)chunk * SECTOR);
		done += chunk;
	}
	lck_mtx_unlock(&vince_mmc_lock);
	return 0;
}
#endif /* ARM64_BOARD_CONFIG_BCM2837 */

