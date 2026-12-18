/*
 * Writable 32 MiB HFS+ RAM disk for /private/var on xiaomi-daisy.
 * Inflates an embedded 32 KiB zlib-compressed case-sensitive HFS+ image
 * into kernel memory, registers /dev/md0, mounts it read-write on /private/var,
 * creates the iOS /private/var directory skeleton, and seeds skip-setup plists.
 */
#if defined(ARM64_BOARD_CONFIG_BCM2837)
#include <sys/param.h>
#include <sys/systm.h>
#include <sys/proc.h>
#include <sys/mount.h>
#include <sys/vnode.h>
#include <sys/fcntl.h>
#include <sys/uio.h>
#include <sys/sysproto.h>
#include <vm/vm_kern.h>
#include <libkern/zlib.h>
#include <kern/kalloc.h>
#include <pexpert/pexpert.h>
#include "daisy_var_image.h"

extern dev_t mdevadd(int devid, uint64_t base, unsigned int size, int phys);

struct daisy_hfs_mount_args64 {
	user64_addr_t fspec;
	uint32_t hfs_uid;
	uint32_t hfs_gid;
	uint16_t hfs_mask;
	uint16_t pad;
	uint32_t hfs_encoding;
	int32_t tz_minuteswest;
	int32_t tz_dsttime;
	int32_t flags;
	int32_t journal_tbuffer_size;
	int32_t journal_flags;
	int32_t journal_disable;
};

static void
daisy_chmod(proc_t p, user_addr_t scratch, const char *path, int mode)
{
	int32_t retval = 0;
	if (copyout(path, scratch + 0x700, strlen(path) + 1) != 0) {
		return;
	}
	struct chmod_args cha = {
		.path = scratch + 0x700,
		.mode = mode,
	};
	(void)chmod(p, &cha, &retval);
}

static void
daisy_mkdir(proc_t p, user_addr_t scratch, const char *path, int mode)
{
	int32_t retval = 0;
	if (copyout(path, scratch + 0x700, strlen(path) + 1) != 0) {
		return;
	}
	struct mkdir_args ma = {
		.path = scratch + 0x700,
		.mode = mode,
	};
	(void)mkdir(p, &ma, &retval);
	/* Bypass kernel umask (022) so non-root daemons (uid 244/501) can write! */
	daisy_chmod(p, scratch, path, mode);
}

static void
daisy_chown(proc_t p, user_addr_t scratch, const char *path, uid_t uid, gid_t gid)
{
	int32_t retval = 0;
	if (copyout(path, scratch + 0x700, strlen(path) + 1) != 0) {
		return;
	}
	struct chown_args ca = {
		.path = scratch + 0x700,
		.uid = (int)uid,
		.gid = (int)gid,
	};
	(void)chown(p, &ca, &retval);
}

static void
daisy_write_file(const char *path, const unsigned char *data, unsigned int len, int mode)
{
	vfs_context_t ctx = vfs_context_current();
	vnode_t vp = NULLVP;
	int resid = 0;
	int err = vnode_open(path, FWRITE | O_CREAT | O_TRUNC, mode, 0, &vp, ctx);
	if (err) {
		printf("DAISY VAR: write %s open err=%d\n", path, err);
		return;
	}
	err = vn_rdwr(UIO_WRITE, vp, (caddr_t)(uintptr_t)data, (int)len, 0,
	    UIO_SYSSPACE, IO_NODELOCKED, vfs_context_ucred(ctx), &resid, vfs_context_proc(ctx));
	(void)vnode_close(vp, FWRITE, ctx);
	if (err) {
		printf("DAISY VAR: write %s io err=%d\n", path, err);
	}
}

static uint8_t daisy_zbuf[65536];
static size_t daisy_zoff = 0;

static void *
daisy_zalloc(__unused void *opaque, uInt items, uInt size)
{
	size_t n = ((size_t)items * (size_t)size + 15u) & ~15u;
	if (daisy_zoff + n > sizeof(daisy_zbuf)) {
		return NULL;
	}
	void *ret = &daisy_zbuf[daisy_zoff];
	daisy_zoff += n;
	bzero(ret, n);
	return ret;
}

static void
daisy_zfree(__unused void *opaque, __unused void *ptr)
{
}

void daisy_mount_var(proc_t p, user_addr_t scratch);

extern int daisy_mmc_var_ready(void);
extern int daisy_mmc_var_read_raw(uint64_t rel_lba, void *buf, uint32_t nsect);
extern int daisy_mmc_var_write_raw(uint64_t rel_lba, const void *buf, uint32_t nsect);
static uint8_t daisy_stream_buf[131072]; /* 128 KiB streaming inflate buffer */

void
daisy_mount_var(proc_t p, user_addr_t scratch)
{
	const char *devpath = "/dev/md0";
	bool using_emmc = false;
	bool fresh_format = true;

	if (daisy_mmc_var_ready()) {
		uint8_t hdr[2048];
		int force_reset = 0;
		PE_parse_boot_argn("daisy_var_reset", &force_reset, sizeof(force_reset));
		bool can_reuse = false;
		if (!force_reset && daisy_mmc_var_read_raw(0, hdr, 4) == 0 &&
		    hdr[1024] == 'H' && (hdr[1025] == 'X' || hdr[1025] == '+')) {
			uint32_t attrs = ((uint32_t)hdr[1028] << 24) | ((uint32_t)hdr[1029] << 16) |
			                 ((uint32_t)hdr[1030] << 8)  | (uint32_t)hdr[1031];
			uint32_t free_blks = ((uint32_t)hdr[1072] << 24) | ((uint32_t)hdr[1073] << 16) |
			                     ((uint32_t)hdr[1074] << 8)  | (uint32_t)hdr[1075];
			bool dirty = (attrs & (1u << 8)) == 0;         /* !kHFSVolumeUnmountedBit */
			bool inconsistent = (attrs & (1u << 14)) != 0; /* kHFSVolumeInconsistentBit */
			uint32_t total_blks = ((uint32_t)hdr[1068] << 24) | ((uint32_t)hdr[1069] << 16) |
			                      ((uint32_t)hdr[1070] << 8)  | (uint32_t)hdr[1071];
			bool low_space = (free_blks < 8192u) || (total_blks != (DAISY_VAR_RAW_SIZE / 4096u));
			printf("DAISY VAR: eMMC hdr attrs=0x%x free=%u (dirty=%d inconsistent=%d low=%d)\n",
			    attrs, free_blks, (int)dirty, (int)inconsistent, (int)low_space);
			if (!dirty && !inconsistent && !low_space) {
				can_reuse = true;
			} else {
				printf("DAISY VAR: volume unhealthy, forcing clean reformat!\n");
			}
		}
		if (can_reuse) {
			printf("DAISY VAR: reusing persistent HFSX on eMMC /dev/daisyvar0 (0 MiB RAM!)\n");
			devpath = "/dev/daisyvar0";
			using_emmc = true;
			fresh_format = false;
		} else {
			printf("DAISY VAR: formatting persistent 1536 MiB HFSX on eMMC /dev/daisyvar0...\n");
			z_stream strm;
			bzero(&strm, sizeof(strm));
			daisy_zoff = 0;
			strm.zalloc = daisy_zalloc;
			strm.zfree = daisy_zfree;
			strm.next_in = (Bytef *)(uintptr_t)daisy_var_hfs_z;
			strm.avail_in = daisy_var_hfs_z_len;
			int zerr = inflateInit(&strm);
			uint32_t chunk_idx = 0, written_chunks = 0;
			uint32_t total_chunks = DAISY_VAR_RAW_SIZE / sizeof(daisy_stream_buf);
			int werr = 0;
			while (zerr == Z_OK && chunk_idx < total_chunks && !werr) {
				strm.next_out = (Bytef *)daisy_stream_buf;
				strm.avail_out = sizeof(daisy_stream_buf);
				zerr = inflate(&strm, Z_NO_FLUSH);
				if (zerr != Z_OK && zerr != Z_STREAM_END) { break; }
				bool need_write = (chunk_idx < 64 || (chunk_idx >= 187 && chunk_idx <= 190) || chunk_idx >= total_chunks - 2);
				if (!need_write) {
					const uint64_t *q = (const uint64_t *)daisy_stream_buf;
					for (size_t i = 0; i < sizeof(daisy_stream_buf) / 8; i++) {
						if (q[i] != 0) { need_write = true; break; }
					}
				}
				if (need_write) {
					werr = daisy_mmc_var_write_raw((uint64_t)chunk_idx * 256u, daisy_stream_buf, 256u);
					written_chunks++;
				}
				chunk_idx++;
			}
			(void)inflateEnd(&strm);
			if (zerr == Z_STREAM_END && !werr) {
				printf("DAISY VAR: formatted /dev/daisyvar0 (%u/%u chunks written, 0 MiB RAM!)\n",
				    written_chunks, total_chunks);
				devpath = "/dev/daisyvar0";
				using_emmc = true;
				fresh_format = true;
			} else {
				printf("DAISY VAR: eMMC format failed zerr=%d werr=%d, falling back to /dev/md0\n", zerr, werr);
			}
		}
	}

	if (!using_emmc) {
		vm_offset_t addr = 0;
		kern_return_t kr = kmem_alloc(kernel_map, &addr, DAISY_VAR_RAW_SIZE,
		    KMA_ZERO | KMA_DATA, VM_KERN_MEMORY_OSFMK);
		if (kr != KERN_SUCCESS || addr == 0) {
			printf("DAISY VAR: kmem_alloc(%u) failed kr=%d\n", DAISY_VAR_RAW_SIZE, kr);
			return;
		}
		z_stream strm;
		bzero(&strm, sizeof(strm));
		daisy_zoff = 0;
		strm.zalloc = daisy_zalloc;
		strm.zfree = daisy_zfree;
		strm.next_in = (Bytef *)(uintptr_t)daisy_var_hfs_z;
		strm.avail_in = daisy_var_hfs_z_len;
		strm.next_out = (Bytef *)addr;
		strm.avail_out = DAISY_VAR_RAW_SIZE;
		int zerr = inflateInit(&strm);
		if (zerr == Z_OK) {
			zerr = inflate(&strm, Z_FINISH);
			(void)inflateEnd(&strm);
		}
		if (zerr != Z_STREAM_END || strm.total_out != DAISY_VAR_RAW_SIZE) {
			printf("DAISY VAR: inflate failed zerr=%d out=%lu\n", zerr, (unsigned long)strm.total_out);
			return;
		}
		dev_t md = mdevadd(0, (uint64_t)addr >> 12, DAISY_VAR_RAW_SIZE >> 12, 0);
		if (md == NODEV) {
			printf("DAISY VAR: mdevadd(0) failed\n");
			return;
		}
	}
	(void)fresh_format;
	const char *mntpath = "/private/var";
	struct daisy_hfs_mount_args64 hma;
	bzero(&hma, sizeof(hma));
	hma.fspec = scratch + 0x160;
	hma.hfs_uid = 0;
	hma.hfs_gid = 0;
	hma.hfs_mask = 0755;
	hma.hfs_encoding = 0;
	hma.flags = 0;

	struct mount_args req = {
		.type = scratch + 0x100,
		.path = scratch + 0x120,
		.flags = 0,
		.data = scratch + 0x200,
	};
	int32_t res = 0;
	int err = copyout("hfs", req.type, 4);
	if (!err) err = copyout(mntpath, req.path, strlen(mntpath) + 1);
	if (!err) err = copyout(devpath, hma.fspec, strlen(devpath) + 1);
	if (!err) err = copyout(&hma, req.data, sizeof(hma));
	if (!err) err = mount(p, &req, &res);
	if (err) {
		printf("DAISY VAR: mount hfs %s -> %s failed: %d\n", devpath, mntpath, err);
		return;
	}
	printf("DAISY VAR: mounted writable 1536 MiB HFS+ %s on %s\n", devpath, mntpath);

	static const char *const dirs[] = {
		"/private/var/db",
		"/private/var/db/timezone",
		"/private/var/db/dslocal",
		"/private/var/db/dslocal/nodes",
		"/private/var/db/dslocal/nodes/Default",
		"/private/var/db/dslocal/nodes/Default/users",
		"/private/var/db/dslocal/nodes/Default/groups",
		"/private/var/db/dslocal/nodes/Default/config",
		"/private/var/run",
		"/private/var/log",
		"/private/var/log/com.apple.xpc.launchd",
		"/private/var/tmp",
		"/private/var/keybags",
		"/private/var/keybags/backup",
		"/private/var/folders",
		"/private/var/preferences",
		"/private/var/root",
		"/private/var/preboot",
		"/private/var/PersonaVolumes",
		"/private/var/Library",
		"/private/var/Library/Preferences",
		"/private/var/Library/Caches",
		"/private/var/containers",
		"/private/var/containers/Data",
		"/private/var/containers/Data/System",
		"/private/var/containers/Data/Application",
		"/private/var/containers/Shared",
		"/private/var/containers/Bundle",
		"/private/var/containers/Bundle/Application",
		"/private/var/containers/Temp",
		"/private/var/containers/Shared/SystemGroup",
		"/private/var/containers/Shared/SystemGroup/systemgroup.com.apple.mobileactivationd",
		"/private/var/containers/Shared/SystemGroup/systemgroup.com.apple.mobileactivationd/Library",
		"/private/var/containers/Shared/SystemGroup/systemgroup.com.apple.mobileactivationd/Library/ucrt",
		"/private/var/containers/Shared/SystemGroup/systemgroup.com.apple.mobileactivationd/Library/dcrt",
		"/private/var/containers/Shared/SystemGroup/systemgroup.com.apple.mobileactivationd/Library/internal",
		"/private/var/containers/Shared/SystemGroup/systemgroup.com.apple.lsdiconservice",
		"/private/var/containers/Shared/SystemGroup/systemgroup.com.apple.lsdiconservice/Library",
		"/private/var/containers/Shared/SystemGroup/systemgroup.com.apple.lsdiconservice/Library/Caches",
		"/private/var/containers/Shared/SystemGroup/systemgroup.com.apple.mobilegestaltcache",
		"/private/var/containers/Shared/SystemGroup/systemgroup.com.apple.mobilegestaltcache/Library",
		"/private/var/containers/Shared/SystemGroup/systemgroup.com.apple.mobilegestaltcache/Library/Caches",
		"/private/var/containers/Shared/SystemGroup/systemgroup.com.apple.configurationprofiles",
		"/private/var/containers/Shared/SystemGroup/systemgroup.com.apple.configurationprofiles/Library",
		"/private/var/containers/Shared/SystemGroup/systemgroup.com.apple.configurationprofiles/Library/ConfigurationProfiles",
		"/private/var/hardware",
		"/private/var/hardware/MobileActivation",
		"/private/var/hardware/dcrt",
		"/private/var/hardware/sdcrt",
		"/private/var/hardware/factory",
		"/private/var/db/TCC",
		"/private/var/db/lsd",
		"/private/var/root/Library",
		"/private/var/root/Library/Caches",
		"/private/var/root/Library/Preferences",
		"/private/var/mobile",
		"/private/var/mobile/Library",
		"/private/var/mobile/Library/Preferences",
		"/private/var/mobile/Library/Caches",
		"/private/var/mobile/Library/Logs",
		"/private/var/mobile/Library/mad",
		"/private/var/mobile/Library/MobileActivation",
		"/private/var/mobile/Library/Lockdown",
		"/private/var/root/Library/Lockdown",
		"/private/var/db/mobileactivationd",
		"/private/var/protected",
		"/private/var/protected/trustd",
		"/private/var/Keychains",
		"/private/var/mobile/Library/TCC",
		"/private/var/mobile/Library/ConfigurationProfiles",
		"/private/var/mobile/Library/SpringBoard",
		"/private/var/mobile/Containers",
		"/private/var/mobile/Documents",
		"/private/var/mobile/Media",
		"/private/var/mobile/tmp",
		"/private/var/dirs_cleaner",
	};
	daisy_chmod(p, scratch, "/private/var", 0777);
	for (size_t i = 0; i < sizeof(dirs) / sizeof(dirs[0]); i++) {
		daisy_mkdir(p, scratch, dirs[i], 0777);
	}
	daisy_chmod(p, scratch, "/private/var/tmp", 01777);
	daisy_chmod(p, scratch, "/private/var/mobile/tmp", 01777);

	daisy_write_file("/private/var/mobile/Library/Preferences/com.apple.purplebuddy.plist",
	    plist_purplebuddy, plist_purplebuddy_len, 0644);
	daisy_write_file("/private/var/mobile/Library/Preferences/com.apple.purplebuddy.notbackedup.plist",
	    plist_purplebuddy_nb, plist_purplebuddy_nb_len, 0644);
	daisy_write_file("/private/var/mobile/Library/Preferences/com.apple.managedconfiguration.notbackedup.plist",
	    plist_mc_nb, plist_mc_nb_len, 0644);
	daisy_write_file("/private/var/mobile/Library/Preferences/com.apple.springboard.plist",
	    plist_springboard, plist_springboard_len, 0644);
	daisy_write_file("/private/var/mobile/Library/Preferences/com.apple.migration.plist",
	    plist_migration, plist_migration_len, 0644);
	static const char *const mobile_paths[] = {
		"/private/var/mobile",
		"/private/var/mobile/Library",
		"/private/var/mobile/Library/Preferences",
		"/private/var/mobile/Library/Caches",
		"/private/var/mobile/Library/Logs",
		"/private/var/mobile/Library/mad",
		"/private/var/mobile/Library/TCC",
		"/private/var/mobile/Library/ConfigurationProfiles",
		"/private/var/mobile/Library/SpringBoard",
		"/private/var/mobile/Containers",
		"/private/var/mobile/Documents",
		"/private/var/mobile/Media",
		"/private/var/mobile/tmp",
		"/private/var/mobile/Library/Preferences/com.apple.purplebuddy.plist",
		"/private/var/mobile/Library/Preferences/com.apple.purplebuddy.notbackedup.plist",
		"/private/var/mobile/Library/Preferences/com.apple.managedconfiguration.notbackedup.plist",
		"/private/var/mobile/Library/Preferences/com.apple.springboard.plist",
		"/private/var/mobile/Library/Preferences/com.apple.migration.plist",
	};
	for (size_t i = 0; i < sizeof(mobile_paths) / sizeof(mobile_paths[0]); i++) {
		daisy_chown(p, scratch, mobile_paths[i], 501, 501);
	}
	printf("DAISY VAR: seeded /private/var skeleton + skip-setup plists (20H392, mobile=501)\n");
	extern void sweet_sample_start(void);
	sweet_sample_start();
}
#endif
