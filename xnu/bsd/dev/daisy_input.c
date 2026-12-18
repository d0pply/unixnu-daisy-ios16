/*
 * xiaomi-daisy (MSM8953 + PM8953) input driver:
 *   1. Keys: Power & Vol- via PM8953 PON INT_RT_STS (0x810, SPMI v2 observer),
 *      Vol+ via TLMM GPIO 85 (active low).
 *   2. RPM SMD client ("rpm_requests", SMEM 0x86300000, APCS IPC bit 0):
 *      enables PM8953 L6 (1.80V VDDIO) and L10 (2.85V AVDD28) for touchscreen.
 *   3. Goodix GT917D touchscreen (I2C 0x5d / 0x14 on BLSP1 QUP3 0x078b7000,
 *      GPIO 10/11 SDA/SCL, GPIO 64 RST, GPIO 65 INT, 1080x2280).
 * Feeds sweet_hid_key() and sweet_hid_touch() in SweetHID.cpp.
 */
#if defined(ARM64_BOARD_CONFIG_BCM2837)
#include <sys/param.h>
#include <sys/systm.h>
#include <kern/clock.h>
#include <kern/thread.h>
#include <kern/sched_prim.h>
#include <machine/machine_routines.h>
#include <pexpert/pexpert.h>

extern vm_offset_t ml_io_map(vm_offset_t, vm_size_t);
extern kern_return_t thread_terminate(thread_t);
extern void sweet_hid_key(int key, int down);
extern void sweet_hid_touch(int finger, int down, int x, int y);
void daisy_input_start(void);

/* --- Hardware addresses (MSM8953 / xiaomi-daisy) --- */
#define SPMI_CORE_PA    0x0200f000u
#define SPMI_OBS_PA     0x02c00000u
#define PON_PPID        0x008u
#define PON_RT_STS      0x0810u

#define TLMM_PA         0x01000000u
#define TLMM_SIZE       0x56000u
#define GPIO_CTL(n)     ((uint32_t)(n) * 0x1000u)
#define GPIO_IO(n)      (GPIO_CTL(n) + 4u)
#define GPIO_SDA        10u
#define GPIO_SCL        11u
#define GPIO_RST        64u
#define GPIO_INT        65u
#define GPIO_VOLUP      85u

#define GCC_QUP3_PA     0x01804000u
#define QUP3_PA         0x078b7000u

#define QUP_CONFIG      0x000u
#define QUP_STATE       0x004u
#define QUP_IO_MODE     0x008u
#define QUP_SW_RESET    0x00cu
#define QUP_OPERATIONAL 0x018u
#define QUP_ERROR_FLAGS 0x01cu
#define QUP_MX_OUT_CNT  0x100u
#define QUP_OUT_FIFO    0x110u
#define QUP_MX_WR_CNT   0x150u
#define QUP_MX_IN_CNT   0x200u
#define QUP_MX_RD_CNT   0x208u
#define QUP_IN_FIFO     0x218u
#define QUP_CLK_CTL     0x400u
#define QUP_I2C_STATUS  0x404u

#define ST_RESET        0u
#define ST_RUN          1u
#define ST_PAUSE        3u
#define ST_MASK         3u
#define ST_VALID        (1u << 2)
#define ST_MAST_GEN     (1u << 4)
#define OP_OUT_NOT_EMPTY (1u << 4)
#define OP_IN_NOT_EMPTY (1u << 5)
#define OP_OUT_SVC      (1u << 8)
#define OP_MX_OUT_DONE  (1u << 10)
#define CFG_NO_INPUT    (1u << 7)
#define CFG_I2C         ((2u << 8) | 15u)
#define IO_REPACK       0xc000u
#define I2C_ERR_MASK    0x38000fcu
#define I2C_NACK        (1u << 3)
#define QUP_ERR_MASK    0x7cu
#define TAG_START       0x100u
#define TAG_DATA        0x200u
#define TAG_STOP        0x300u
#define TAG_REC         0x400u
#define CLK_CTL_100K    0x35du

#define SMEM_PA         0x86300000u
#define SMEM_SIZE       0x00100000u
#define APCS_PA         0x0B011000u
#define APCS_IPC        0x008u
#define APCS_IPC_RPM    (1u << 0)

static vm_offset_t di_tlmm, di_spmi_obs, di_gcc, di_qup;
static uint32_t di_in_fifo = 32, di_out_fifo = 32;
static uint8_t di_gt_addr = 0x5du;
static int di_keys_chan, di_touch_chan;
static bool di_started;

static inline uint32_t
di_rd(vm_offset_t base, uint32_t off)
{
	uint32_t v = *(volatile uint32_t *)(base + off);
	__asm__ volatile("dmb oshld" ::: "memory");
	return v;
}

static inline void
di_wr(vm_offset_t base, uint32_t off, uint32_t val)
{
	__asm__ volatile("dmb oshst" ::: "memory");
	*(volatile uint32_t *)(base + off) = val;
	__asm__ volatile("dsb osh" ::: "memory");
}

static void
di_sleep(int *chan, unsigned ms)
{
	uint64_t deadline;
	clock_interval_to_deadline(ms, NSEC_PER_MSEC, &deadline);
	(void)assert_wait_deadline(chan, THREAD_UNINT, deadline);
	thread_block(THREAD_CONTINUE_NULL);
}

static void
tlmm_cfg(unsigned pin, unsigned func, unsigned pull, unsigned drive, bool out, bool high)
{
	if (out) {
		di_wr(di_tlmm, GPIO_IO(pin), (di_rd(di_tlmm, GPIO_IO(pin)) & ~2u) | (high ? 2u : 0u));
	}
	uint32_t cfg = di_rd(di_tlmm, GPIO_CTL(pin)) & ~0x3ffu;
	di_wr(di_tlmm, GPIO_CTL(pin), cfg | (func << 2) | pull | (drive << 6) | (out ? 0x200u : 0u));
}

/* ==================== 1. RPM SMD (L6 1.8V + L10 2.85V) ==================== */

#define RPM_MSG_RAM_PA   0x00060000u
#define RPM_MSG_RAM_SIZE 0x00008000u

#define SMEM_PTABLE_OFF  (SMEM_SIZE - 0x1000u)
#define SMEM_PTABLE_ENT  48u
#define SMEM_PART_HDR    32u
#define SMEM_PRIV_ENT    16u
#define SMEM_PRIV_CANARY 0xa5a5u

#define SMD_ST_CLOSED   0u
#define SMD_ST_OPENING  1u
#define SMD_ST_OPENED   2u

static inline uint32_t
smem_rd32(vm_offset_t smem, uint32_t off)
{
	if ((off & 3u) || off > SMEM_SIZE - 4u) { return 0; }
	return *(volatile uint32_t *)(smem + off);
}

static bool
smem_global_get(vm_offset_t smem, vm_offset_t rpm_ram, uint32_t item, vm_offset_t *va, uint32_t *sz)
{
	if (item >= 512) { return false; }
	uint32_t e = 0xD0u + item * 16u;
	uint32_t alloc = *(volatile uint32_t *)(smem + e);
	uint32_t o     = *(volatile uint32_t *)(smem + e + 4u);
	uint32_t s     = *(volatile uint32_t *)(smem + e + 8u);
	uint32_t aux   = *(volatile uint32_t *)(smem + e + 12u) & ~3u;
	if (!alloc || !s) { return false; }
	if (aux == 0u) {
		if (!o || o > SMEM_SIZE || s > SMEM_SIZE - o) { return false; }
		*va = smem + o;
	} else if (rpm_ram && aux >= RPM_MSG_RAM_PA && aux < RPM_MSG_RAM_PA + RPM_MSG_RAM_SIZE) {
		uint32_t ro = (aux - RPM_MSG_RAM_PA) + o;
		if (ro > RPM_MSG_RAM_SIZE || s > RPM_MSG_RAM_SIZE - ro) { return false; }
		*va = rpm_ram + ro;
	} else {
		return false;
	}
	*sz = s;
	return true;
}

static bool
smem_part_find(vm_offset_t smem, uint32_t host, uint32_t *po, uint32_t *ps)
{
	if (smem_rd32(smem, SMEM_PTABLE_OFF) != 0x434f5424u ||
	    smem_rd32(smem, SMEM_PTABLE_OFF + 4u) != 1u) {
		return false;
	}
	uint32_t n = smem_rd32(smem, SMEM_PTABLE_OFF + 8u);
	if (n > 64u) { return false; }
	for (uint32_t i = 0; i < n; i++) {
		uint32_t e = SMEM_PTABLE_OFF + 32u + i * SMEM_PTABLE_ENT;
		uint32_t o = smem_rd32(smem, e);
		uint32_t s = smem_rd32(smem, e + 4u);
		uint32_t h = smem_rd32(smem, e + 12u);
		uint32_t h0 = h & 0xffffu, h1 = h >> 16;
		bool match = (host == 0xfffeu) ? (h0 == 0xfffeu && h1 == 0xfffeu)
		    : ((h0 == 0u && h1 == host) || (h1 == 0u && h0 == host));
		if (!o || !s || !match) { continue; }
		if (o > SMEM_SIZE || s > SMEM_SIZE - o) { continue; }
		if (smem_rd32(smem, o) != 0x54525024u || smem_rd32(smem, o + 8u) != s) { continue; }
		*po = o;
		*ps = s;
		return true;
	}
	return false;
}

static bool
smem_part_get(vm_offset_t smem, uint32_t po, uint32_t ps, uint32_t item, vm_offset_t *va, uint32_t *sz)
{
	uint32_t used = smem_rd32(smem, po + 12u);
	if (used > ps) { return false; }
	uint32_t e = po + SMEM_PART_HDR, end = po + used;
	for (int n = 0; e + SMEM_PRIV_ENT <= end && n < 1024; n++) {
		uint32_t w0 = smem_rd32(smem, e);
		uint32_t s  = smem_rd32(smem, e + 4u);
		uint32_t w2 = smem_rd32(smem, e + 8u);
		uint32_t pad_hdr = w2 >> 16, pad_data = w2 & 0xffffu;
		if ((w0 & 0xffffu) != SMEM_PRIV_CANARY || s > ps || pad_data > s) { return false; }
		uint32_t d = e + SMEM_PRIV_ENT + pad_hdr;
		if ((w0 >> 16) == item) {
			if (d > SMEM_SIZE || s > SMEM_SIZE - d) { return false; }
			*va = smem + d;
			*sz = s - pad_data;
			return true;
		}
		e = d + s;
	}
	return false;
}

static bool
smem_any_get(vm_offset_t smem, vm_offset_t rpm_ram, uint32_t po, uint32_t ps, uint32_t item,
    vm_offset_t *va, uint32_t *sz)
{
	if (po && smem_part_get(smem, po, ps, item, va, sz)) { return true; }
	return smem_global_get(smem, rpm_ram, item, va, sz);
}

/* Helpers supporting both byte-access (info=40B) and word-access (info=88B, RPM MSG RAM) */
static inline uint32_t smd_rd_state(vm_offset_t info, bool word, bool rx)
{
	vm_offset_t base = info + (rx ? (word ? 44u : 20u) : 0u);
	return *(volatile uint32_t *)(base + 0u);
}

static inline void smd_wr_state(vm_offset_t info, bool word, uint32_t v)
{
	*(volatile uint32_t *)(info + 0u) = v;
}

/* flag index: 0=fDSR, 1=fCTS, 2=fCD, 3=fRI, 4=fHEAD, 5=fTAIL, 6=fSTATE, 7=fBLOCK */
static inline void smd_wr_flag(vm_offset_t info, bool word, uint32_t idx, uint32_t v)
{
	if (word) {
		*(volatile uint32_t *)(info + 4u + idx * 4u) = v;
	} else {
		*(volatile uint8_t *)(info + 4u + idx) = (uint8_t)v;
	}
}

static inline uint32_t smd_rd_tail(vm_offset_t info, bool word, bool rx)
{
	vm_offset_t base = info + (rx ? (word ? 44u : 20u) : 0u);
	return *(volatile uint32_t *)(base + (word ? 36u : 12u));
}

static inline void smd_wr_tail(vm_offset_t info, bool word, bool rx, uint32_t v)
{
	vm_offset_t base = info + (rx ? (word ? 44u : 20u) : 0u);
	*(volatile uint32_t *)(base + (word ? 36u : 12u)) = v;
}

static inline uint32_t smd_rd_head(vm_offset_t info, bool word, bool rx)
{
	vm_offset_t base = info + (rx ? (word ? 44u : 20u) : 0u);
	return *(volatile uint32_t *)(base + (word ? 40u : 16u));
}

static inline void smd_wr_head(vm_offset_t info, bool word, uint32_t v)
{
	*(volatile uint32_t *)(info + (word ? 40u : 16u)) = v;
}

static void
rpm_fifo_write(vm_offset_t fifo, uint32_t half, uint32_t *head, const uint8_t *src, uint32_t len)
{
	uint32_t h = *head;
	if (((h | len) & 3u) == 0u) {
		for (uint32_t i = 0; i < len; i += 4u) {
			uint32_t w;
			memcpy(&w, src + i, 4u);
			*(volatile uint32_t *)(fifo + h) = w;
			h = (h + 4u) & (half - 1u);
		}
	} else {
		for (uint32_t i = 0; i < len; i++) {
			*(volatile uint8_t *)(fifo + h) = src[i];
			h = (h + 1u) & (half - 1u);
		}
	}
	*head = h;
}

static void
rpm_fifo_read(vm_offset_t fifo, uint32_t half, uint32_t *tail, uint8_t *dst, uint32_t len)
{
	uint32_t t = *tail;
	if (((t | len) & 3u) == 0u) {
		for (uint32_t i = 0; i < len; i += 4u) {
			uint32_t w = *(volatile uint32_t *)(fifo + half + t);
			if (dst) { memcpy(dst + i, &w, 4u); }
			t = (t + 4u) & (half - 1u);
		}
	} else {
		for (uint32_t i = 0; i < len; i++) {
			uint8_t b = *(volatile uint8_t *)(fifo + half + t);
			if (dst) { dst[i] = b; }
			t = (t + 1u) & (half - 1u);
		}
	}
	*tail = t;
}

static bool
daisy_rpm_enable_touch_power(void)
{
	vm_offset_t smem = ml_io_map(SMEM_PA, SMEM_SIZE);
	vm_offset_t rpm_ram = ml_io_map(RPM_MSG_RAM_PA, RPM_MSG_RAM_SIZE);
	vm_offset_t apcs = ml_io_map(APCS_PA, 0x1000u);
	if (!smem || !rpm_ram || !apcs) {
		printf("DAISY RPM: map failed smem=%p rpm=%p apcs=%p\n", (void *)smem, (void *)rpm_ram, (void *)apcs);
		return false;
	}

	/* Search global SMEM, global partition (0xfffe), and RPM private partition (host 6) */
	uint32_t parts_o[3] = { 0, 0, 0 }, parts_s[3] = { 0, 0, 0 };
	int nparts = 1; /* index 0 = global SMEM TOC */
	if (smem_part_find(smem, 6u, &parts_o[nparts], &parts_s[nparts])) { nparts++; }
	if (smem_part_find(smem, 0xfffeu, &parts_o[nparts], &parts_s[nparts])) { nparts++; }

	static const struct { uint32_t alloc, info, fifo; } tbls[2] = { { 13, 14, 338 }, { 266, 138, 202 } };
	vm_offset_t info = 0, fifo = 0;
	uint32_t half = 0, isz = 0;
	bool word_mode = false;

	for (int p = 0; p < nparts && !info; p++) {
		for (int t = 0; t < 2 && !info; t++) {
			vm_offset_t tva = 0;
			uint32_t tsz = 0;
			if (!smem_any_get(smem, rpm_ram, parts_o[p], parts_s[p], tbls[t].alloc, &tva, &tsz)) {
				continue;
			}
			for (uint32_t i = 0; i < 64 && (i + 1u) * 32u <= tsz; i++) {
				vm_offset_t e = tva + i * 32u;
				char nm[21];
				for (int j = 0; j < 20; j++) {
					char c = *(volatile char *)(e + (uint32_t)j);
					nm[j] = (c >= 0x20 && c < 0x7f) ? c : 0;
				}
				nm[20] = 0;
				uint32_t cid = *(volatile uint32_t *)(e + 20u);
				uint32_t flags = *(volatile uint32_t *)(e + 24u);
				if (!nm[0] || strncmp(nm, "rpm_requests", 20) != 0) {
					continue;
				}
				vm_offset_t iva = 0, fva = 0;
				uint32_t fsz = 0;
				if (!smem_any_get(smem, rpm_ram, parts_o[p], parts_s[p], tbls[t].info + cid, &iva, &isz) ||
				    !smem_any_get(smem, rpm_ram, parts_o[p], parts_s[p], tbls[t].fifo + cid, &fva, &fsz) ||
				    isz < 40u || fsz < 0x100u || (fsz & (fsz - 1u))) {
					printf("DAISY RPM: saw rpm_requests p=%d t=%d cid=%u flags=0x%x but info/fifo invalid (isz=%u fsz=%u)\n",
					    p, t, cid, flags, isz, fsz);
					continue;
				}
				info = iva;
				fifo = fva;
				half = fsz / 2u;
				word_mode = (isz >= 88u);
				printf("DAISY RPM: found rpm_requests p=%d cid=%u flags=0x%x isz=%u half=%u word=%d\n",
				    p, cid, flags, isz, half, (int)word_mode);
				break;
			}
		}
	}

	if (!info) {
		uint32_t toc_mag = smem_rd32(smem, SMEM_PTABLE_OFF);
		uint32_t toc_cnt = smem_rd32(smem, SMEM_PTABLE_OFF + 8u);
		printf("DAISY RPM: rpm_requests NOT found (toc=0x%x cnt=%u nparts=%d)\n", toc_mag, toc_cnt, nparts);
		for (uint32_t i = 0; i < toc_cnt && i < 16u; i++) {
			uint32_t e = SMEM_PTABLE_OFF + 32u + i * SMEM_PTABLE_ENT;
			uint32_t h = smem_rd32(smem, e + 12u);
			printf("DAISY RPM: ptable[%u] off=0x%x sz=0x%x h0=%u h1=%u\n",
			    i, smem_rd32(smem, e), smem_rd32(smem, e + 4u), h & 0xffffu, h >> 16);
		}
		return false;
	}

	/* Open SMD channel */
	uint32_t tx_st = smd_rd_state(info, word_mode, false);
	uint32_t rx_st = smd_rd_state(info, word_mode, true);
	printf("DAISY RPM: initial state tx=%u rx=%u\n", tx_st, rx_st);

	if (tx_st != SMD_ST_OPENED) {
		smd_wr_tail(info, word_mode, false, 0);
		smd_wr_head(info, word_mode, 0);
		smd_wr_flag(info, word_mode, 0, 1); /* fDSR */
		smd_wr_flag(info, word_mode, 1, 1); /* fCTS */
		smd_wr_flag(info, word_mode, 2, 1); /* fCD */
		smd_wr_flag(info, word_mode, 6, 1); /* fSTATE */
		smd_wr_state(info, word_mode, SMD_ST_OPENING);
		di_wr(apcs, APCS_IPC, APCS_IPC_RPM);
		for (int w = 0; w < 200; w++) {
			rx_st = smd_rd_state(info, word_mode, true);
			if (rx_st == SMD_ST_OPENING || rx_st == SMD_ST_OPENED) { break; }
			di_sleep(&di_touch_chan, 5);
		}
		smd_wr_flag(info, word_mode, 6, 1); /* fSTATE */
		smd_wr_state(info, word_mode, SMD_ST_OPENED);
		di_wr(apcs, APCS_IPC, APCS_IPC_RPM);
		for (int w = 0; w < 200; w++) {
			rx_st = smd_rd_state(info, word_mode, true);
			if (rx_st == SMD_ST_OPENED) { break; }
			di_sleep(&di_touch_chan, 5);
		}
		printf("DAISY RPM: opened state tx=%u rx=%u\n",
		    smd_rd_state(info, word_mode, false), smd_rd_state(info, word_mode, true));
		if (rx_st != SMD_ST_OPENED) {
			return false;
		}
	}

	/* Send RPM ACTIVE_STATE requests for PM8953 L6 (1.80V) and L10 (2.85V) */
	const struct { uint32_t id; uint32_t uv; const char *name; } ldos[2] = {
		{ 6u,  1800000u, "L6(VDDIO 1.8V)" },
		{ 10u, 2850000u, "L10(AVDD 2.85V)" },
	};
	for (int k = 0; k < 2; k++) {
		uint32_t buf[18];
		bzero(buf, sizeof(buf));
		uint32_t payload_len = 8u + 20u + 24u; /* 52 bytes */
		/* SMD packet header (20 bytes) */
		buf[0] = payload_len;
		/* qcom_rpm_header (8 bytes) */
		buf[5] = 0x00716572u;     /* "req\0" */
		buf[6] = 20u + 24u;       /* 44 bytes */
		/* qcom_rpm_request (20 bytes) */
		buf[7] = (uint32_t)(k + 1); /* msg_id */
		buf[8] = 0u;              /* ACTIVE_STATE */
		buf[9] = 0x616f646cu;     /* "ldoa" */
		buf[10] = ldos[k].id;
		buf[11] = 24u;            /* data_len */
		/* KVP 1: "swen" = 1 */
		buf[12] = 0x6e657773u;
		buf[13] = 4u;
		buf[14] = 1u;
		/* KVP 2: "uV\0\0" = uv */
		buf[15] = 0x00005675u;
		buf[16] = 4u;
		buf[17] = ldos[k].uv;

		uint32_t head = smd_rd_head(info, word_mode, false);
		rpm_fifo_write(fifo, half, &head, (const uint8_t *)buf, 20u + payload_len);
		__asm__ volatile("dsb osh" ::: "memory");
		smd_wr_head(info, word_mode, head);
		smd_wr_flag(info, word_mode, 4, 1); /* fHEAD */
		di_wr(apcs, APCS_IPC, APCS_IPC_RPM);

		/* Wait for ACK on rx FIFO */
		bool ack = false;
		for (int w = 0; w < 100; w++) {
			uint32_t rh = smd_rd_head(info, word_mode, true);
			uint32_t rt = smd_rd_tail(info, word_mode, true);
			uint32_t avail = (rh - rt) & (half - 1u);
			if (avail >= 20u) {
				uint32_t rhdr[5];
				rpm_fifo_read(fifo, half, &rt, (uint8_t *)rhdr, 20u);
				uint32_t plen = rhdr[0];
				if (plen <= avail - 20u) {
					rpm_fifo_read(fifo, half, &rt, NULL, plen);
					smd_wr_tail(info, word_mode, true, rt);
					smd_wr_flag(info, word_mode, 5, 1); /* fTAIL */
					di_wr(apcs, APCS_IPC, APCS_IPC_RPM);
					printf("DAISY RPM: %s enabled (ack len=%u)\n", ldos[k].name, plen);
					ack = true;
					break;
				}
			}
			di_sleep(&di_touch_chan, 5);
		}
		if (!ack) {
			printf("DAISY RPM: %s no ack (tx_h=%u rx_h=%u rx_t=%u)\n", ldos[k].name,
			    smd_rd_head(info, word_mode, false),
			    smd_rd_head(info, word_mode, true),
			    smd_rd_tail(info, word_mode, true));
		}
	}
	return true;
}

/* ==================== 2. KEYS (PM8953 PON + GPIO 85) ==================== */

static bool
di_spmi_read(uint16_t addr, uint8_t *out)
{
	di_wr(di_spmi_obs, 0x00u, (1u << 27) | ((uint32_t)(addr & 0xffu) << 4));
	for (unsigned i = 0; i < 1000; i++) {
		uint32_t s = di_rd(di_spmi_obs, 0x08u);
		if (s & 0x0eu) { return false; }
		if (s & 1u) {
			*out = (uint8_t)di_rd(di_spmi_obs, 0x18u);
			return true;
		}
		delay(1);
	}
	return false;
}

static void
daisy_keys_thread(__unused void *arg, __unused wait_result_t result)
{
	int state[3] = { 0, 0, 0 };
	for (;;) {
		uint8_t pon = 0;
		bool ok = di_spmi_obs ? di_spmi_read(PON_RT_STS, &pon) : false;
		int now[3] = {
			ok ? !!(pon & 1u) : 0,                           /* 0: Power */
			!(di_rd(di_tlmm, GPIO_IO(GPIO_VOLUP)) & 1u),     /* 1: Vol+ (GPIO 85 active low) */
			ok ? !!(pon & 2u) : 0,                           /* 2: Vol- */
		};
		for (int k = 0; k < 3; k++) {
			if ((k == 1 || ok) && now[k] != state[k]) {
				state[k] = now[k];
				printf("DAISY INPUT: key %d %s\n", k, state[k] ? "down" : "up");
				sweet_hid_key(k, state[k]);
			}
		}
		di_sleep(&di_keys_chan, 20);
	}
}

/* ==================== 3. QUP3 I2C + GOODIX GT917D ==================== */

static int
qup_poll(uint32_t want, uint32_t mask)
{
	for (int i = 0; i < 1000; i++) {
		uint32_t s = di_rd(di_qup, QUP_STATE);
		if ((s & ST_VALID) && (s & mask) == want) { return 0; }
		delay(1);
	}
	return -1;
}

static int
qup_set_state(uint32_t st)
{
	if (qup_poll(0, 0)) { return -1; }
	di_wr(di_qup, QUP_STATE, st);
	return qup_poll(st, ST_MASK);
}

static int
qup_check_err(void)
{
	uint32_t be = di_rd(di_qup, QUP_I2C_STATUS) & I2C_ERR_MASK;
	uint32_t qe = di_rd(di_qup, QUP_ERROR_FLAGS) & QUP_ERR_MASK;
	if (!be && !qe) { return 0; }
	if (qe) { di_wr(di_qup, QUP_ERROR_FLAGS, qe); }
	if (be) { di_wr(di_qup, QUP_I2C_STATUS, be); }
	di_wr(di_qup, QUP_STATE, ST_RESET);
	return (be & I2C_NACK) ? -2 : -3;
}

static int
qup_msg(uint8_t addr7, int rd, const uint8_t *tx, uint8_t *rx, uint32_t n)
{
	uint32_t addr8 = ((uint32_t)addr7 << 1) | (rd ? 1u : 0u);
	uint32_t ntx = rd ? 2u : n + 1u;
	uint32_t cfg = CFG_I2C, got = 0;
	int r;

	if (!n || (rd ? n > di_in_fifo : ntx > di_out_fifo)) { return -5; }
	di_wr(di_qup, QUP_SW_RESET, 1);
	if (qup_poll(ST_RESET, ST_MASK)) { return -1; }
	di_wr(di_qup, QUP_CONFIG, CFG_I2C);
	if (qup_poll(ST_MAST_GEN, ST_MAST_GEN)) { return -1; }
	di_wr(di_qup, QUP_MX_OUT_CNT, 0);
	di_wr(di_qup, QUP_MX_WR_CNT, ntx);
	if (rd) {
		di_wr(di_qup, QUP_MX_IN_CNT, 0);
		di_wr(di_qup, QUP_MX_RD_CNT, n);
	} else {
		cfg |= CFG_NO_INPUT;
	}
	di_wr(di_qup, QUP_CONFIG, cfg);
	di_wr(di_qup, QUP_IO_MODE, IO_REPACK);
	if (qup_set_state(ST_RUN)) { return -1; }
	di_wr(di_qup, QUP_CLK_CTL, CLK_CTL_100K);
	if (qup_set_state(ST_PAUSE)) { return -1; }

	if (rd) {
		di_wr(di_qup, QUP_OUT_FIFO, ((TAG_REC | (n & 0xffu)) << 16) | TAG_START | addr8);
	} else {
		uint32_t val = TAG_START | addr8;
		for (uint32_t i = 0; i < n; i++) {
			uint32_t e = (i == n - 1u ? TAG_STOP : TAG_DATA) | tx[i];
			if (i & 1u) {
				val = e;
				if (i == n - 1u) { di_wr(di_qup, QUP_OUT_FIFO, val); }
			} else {
				di_wr(di_qup, QUP_OUT_FIFO, val | (e << 16));
			}
		}
	}
	if (qup_set_state(ST_RUN)) { return -1; }

	for (int t = 0; t < 10000; t++) {
		if ((r = qup_check_err())) { return r; }
		uint32_t op = di_rd(di_qup, QUP_OPERATIONAL);
		if (rd) {
			while (got < n && (di_rd(di_qup, QUP_OPERATIONAL) & OP_IN_NOT_EMPTY)) {
				uint32_t v = di_rd(di_qup, QUP_IN_FIFO);
				rx[got++] = (uint8_t)v;
				if (got < n) { rx[got++] = (uint8_t)(v >> 16); }
			}
			if (got == n) { break; }
		} else if (!(op & OP_OUT_NOT_EMPTY) && (op & (OP_MX_OUT_DONE | OP_OUT_SVC))) {
			break;
		}
		delay(2);
	}
	if (rd && got < n) { return -4; }
	for (int t = 0; t < 2000 && (di_rd(di_qup, QUP_I2C_STATUS) & (1u << 8)); t++) { delay(1); }
	return qup_check_err();
}

static int
gt_read(uint16_t reg, uint8_t *buf, uint32_t n)
{
	uint8_t a[2] = { (uint8_t)(reg >> 8), (uint8_t)(reg & 0xffu) };
	int r = qup_msg(di_gt_addr, 0, a, NULL, 2);
	if (!r) { r = qup_msg(di_gt_addr, 1, NULL, buf, n); }
	return r;
}

static int
gt_write_u8(uint16_t reg, uint8_t val)
{
	uint8_t a[3] = { (uint8_t)(reg >> 8), (uint8_t)(reg & 0xffu), val };
	return qup_msg(di_gt_addr, 0, a, NULL, 3);
}

static void
daisy_touch_thread(__unused void *arg, __unused wait_result_t result)
{
	/* 1. Power on L6 (1.8V) + L10 (2.85V) via RPM SMD */
	(void)daisy_rpm_enable_touch_power();
	di_sleep(&di_touch_chan, 20);

	/* 2. Configure QUP3 pins & Goodix reset + INT-sync sequence (INT=LOW -> addr 0x5d) */
	tlmm_cfg(GPIO_SDA, 2, 0, 0, false, false);
	tlmm_cfg(GPIO_SCL, 2, 0, 0, false, false);
	tlmm_cfg(GPIO_INT, 0, 0, 0, true, false);   /* INT LOW during reset -> 0x5d */
	tlmm_cfg(GPIO_RST, 0, 0, 3, true, false);   /* RST LOW */
	di_sleep(&di_touch_chan, 20);
	tlmm_cfg(GPIO_RST, 0, 0, 3, true, true);    /* RST HIGH */
	di_sleep(&di_touch_chan, 60);               /* Hold INT LOW >=55ms for Goodix INT-sync */
	tlmm_cfg(GPIO_INT, 0, 0, 0, false, false);  /* INT floating input (NO_PULL) */
	di_sleep(&di_touch_chan, 50);

	/* 3. Enable QUP3 clock */
	if (di_rd(di_gcc, 0x20u) & 0x80000000u) {
		di_wr(di_gcc, 0x04u, 0);
		di_wr(di_gcc, 0x00u, di_rd(di_gcc, 0x00u) | 1u);
		for (int i = 0; i < 1000 && (di_rd(di_gcc, 0x00u) & 1u); i++) { delay(1); }
		di_wr(di_gcc, 0x20u, di_rd(di_gcc, 0x20u) | 1u);
		for (int i = 0; i < 1000 && (di_rd(di_gcc, 0x20u) & 0x80000000u); i++) { delay(1); }
	}
	di_wr(di_qup, QUP_SW_RESET, 1);
	(void)qup_poll(ST_RESET, ST_MASK);
	static const uint8_t blk[4] = { 4, 16, 32, 0 };
	uint32_t io = di_rd(di_qup, QUP_IO_MODE);
	uint32_t ob = blk[io & 3u], ib = blk[(io >> 5) & 3u];
	if (ob && ib) {
		di_out_fifo = ob / 2u * (2u << ((io >> 2) & 7u));
		di_in_fifo  = ib / 2u * (2u << ((io >> 7) & 7u));
	}

	/* 4. Probe Goodix GT917D at 0x5d, fallback 0x14 */
	uint8_t pid[4] = { 0, 0, 0, 0 };
	di_gt_addr = 0x5du;
	int r = gt_read(0x8140u, pid, 4);
	if (r != 0) {
		di_gt_addr = 0x14u;
		r = gt_read(0x8140u, pid, 4);
	}
	if (r != 0) {
		printf("DAISY TOUCH: Goodix probe failed at 0x5d and 0x14 (rc=%d)\n", r);
		thread_terminate(current_thread());
		return;
	}
	uint8_t info_blk[10] = { 0 };
	uint8_t cmd_reg = 0xff, cfg9 = 0xff, cfg1 = 0xff, st0 = 0xff;
	(void)gt_read(0x8140u, info_blk, 10);
	(void)gt_read(0x8040u, &cmd_reg, 1);
	(void)gt_read(0x8047u, &cfg9, 1);
	(void)gt_read(0x8050u, &cfg1, 1);
	(void)gt_read(0x814Eu, &st0, 1);
	uint16_t fw = (uint16_t)(info_blk[4] | ((uint16_t)info_blk[5] << 8));
	uint16_t xmax = (uint16_t)(info_blk[6] | ((uint16_t)info_blk[7] << 8));
	uint16_t ymax = (uint16_t)(info_blk[8] | ((uint16_t)info_blk[9] << 8));
	printf("DAISY TOUCH: Goodix GT%c%c%c%c at 0x%02x fw=0x%04x max=%ux%u cmd=0x%02x cfg9=0x%02x cfg1=0x%02x st=0x%02x int=%u\n",
	    pid[0], pid[1], pid[2], pid[3], di_gt_addr, fw, xmax, ymax, cmd_reg, cfg9, cfg1, st0,
	    di_rd(di_tlmm, GPIO_IO(GPIO_INT)) & 1u);
	(void)gt_write_u8(0x8040u, 0x00u); /* enter read-coordinates mode */
	(void)gt_write_u8(0x814Eu, 0x00u); /* clear initial buffer status */

	/* 5. Poll loop (10 ms) */
	bool down[5] = { false, false, false, false, false };
	int lx[5] = { 0 }, ly[5] = { 0 };
	int err_logs = 0, st_logs = 0, int_logs = 0;
	uint32_t last_int = di_rd(di_tlmm, GPIO_IO(GPIO_INT)) & 1u;
	for (;;) {
		uint32_t cur_int = di_rd(di_tlmm, GPIO_IO(GPIO_INT)) & 1u;
		uint8_t st = 0;
		int rc = gt_read(0x814Eu, &st, 1);
		if (cur_int != last_int) {
			last_int = cur_int;
			if (int_logs < 8) {
				int_logs++;
				printf("DAISY TOUCH: INT->%u rc=%d st=0x%02x\n", cur_int, rc, st);
			}
		}
		if (rc != 0 && err_logs < 8) {
			err_logs++;
			printf("DAISY TOUCH: read 0x814E err=%d\n", rc);
		}
		if (rc == 0 && st != 0 && st_logs < 8) {
			st_logs++;
			printf("DAISY TOUCH: st=0x%02x\n", st);
		}
		if (rc == 0 && (st & 0x80u)) {
			uint32_t cnt = st & 0x0fu;
			if (cnt > 5u) { cnt = 5u; }
			bool seen[5] = { false, false, false, false, false };
			uint8_t pts[40];
			bool read_ok = true;
			if (cnt > 0) {
				uint32_t first = cnt > 3u ? 3u : cnt;
				if (gt_read(0x814Fu, pts, first * 8u) != 0) { read_ok = false; }
				if (read_ok && cnt > 3u) {
					if (gt_read(0x814Fu + 24u, pts + 24u, (cnt - 3u) * 8u) != 0) { read_ok = false; }
				}
			}
			(void)gt_write_u8(0x814Eu, 0);
			if (read_ok) {
				for (uint32_t i = 0; i < cnt; i++) {
					const uint8_t *p = &pts[i * 8u];
					int id = p[0] & 0x0fu;
					if (id < 0 || id >= 5) { continue; }
					int x = (int)(p[1] | ((uint32_t)p[2] << 8));
					int y = (int)(p[3] | ((uint32_t)p[4] << 8));
					seen[id] = true;
					down[id] = true;
					lx[id] = x;
					ly[id] = y;
					sweet_hid_touch(id, 1, x, y);
				}
				for (int id = 0; id < 5; id++) {
					if (down[id] && !seen[id]) {
						down[id] = false;
						sweet_hid_touch(id, 0, lx[id], ly[id]);
					}
				}
			}
		}
		di_sleep(&di_touch_chan, 10);
	}
}

void
daisy_input_start(void)
{
	if (di_started) { return; }
	di_started = true;

	di_tlmm = ml_io_map(TLMM_PA, TLMM_SIZE);
	di_gcc  = ml_io_map(GCC_QUP3_PA, 0x1000u);
	di_qup  = ml_io_map(QUP3_PA, 0x1000u);

	vm_offset_t spmi_core = ml_io_map(SPMI_CORE_PA, 0x1000u);
	if (spmi_core) {
		for (uint32_t apid = 0; apid < 256; apid++) {
			uint32_t m = di_rd(spmi_core, 0x800u + 4u * apid);
			if (m && ((m >> 8) & 0xfffu) == PON_PPID) {
				di_spmi_obs = ml_io_map(SPMI_OBS_PA + 0x8000u * apid, 0x1000u);
				printf("DAISY INPUT: PM8953 PON apid=%u ready\n", apid);
				break;
			}
		}
	}

	thread_t th = THREAD_NULL;
	if (di_tlmm && kernel_thread_start(daisy_keys_thread, NULL, &th) == KERN_SUCCESS) {
		thread_deallocate(th);
	}
	if (di_tlmm && di_gcc && di_qup &&
	    kernel_thread_start(daisy_touch_thread, NULL, &th) == KERN_SUCCESS) {
		thread_deallocate(th);
	}
}
#endif
