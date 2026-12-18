import os, struct, hashlib

ref_path = os.path.expanduser('~/iosplayground/daisy-xnu-ios44.img')
raw_path = os.path.expanduser('~/iosplayground/UniXNU/out/daisy/ios-16.7.16-20H392/daisy/boot/boot.img')
out_path = os.path.expanduser('~/iosplayground/daisy-xnu-ios64.img')

def align(n, p):
    return ((n + p - 1) // p) * p

ref = open(ref_path, 'rb').read()
raw = open(raw_path, 'rb').read()

_, ksz_r, _, _, _, _, _, _, psz_r = struct.unpack('<8sIIIIIIII', ref[:40])
_, ksz_n, _, rsz_n, _, _, _, _, psz_n = struct.unpack('<8sIIIIIIII', raw[:40])
assert psz_r == 2048 and psz_n == 2048

# Extract proven 3783-byte daisy.dtb from ios44
ref_k = ref[psz_r : psz_r + ksz_r]
ref_fdt_idx = ref_k.rfind(b'\xd0\x0d\xfe\xed')
assert ref_fdt_idx > 0
ios44_dtb = ref_k[ref_fdt_idx:]
assert len(ios44_dtb) == 3783

# Extract newly built gzip(SILICIUM_UEFI.fd) from raw boot.img (everything before its appended dtb)
raw_k = raw[psz_n : psz_n + ksz_n]
raw_fdt_idx = raw_k.rfind(b'\xd0\x0d\xfe\xed')
assert raw_fdt_idx > 0
new_uefi_gz = raw_k[:raw_fdt_idx]

new_k = new_uefi_gz + ios44_dtb
new_kpages = new_k + bytes(align(len(new_k), psz_n) - len(new_k))

raw_roff = psz_n + align(ksz_n, psz_n)
raw_rpages = raw[raw_roff : raw_roff + align(rsz_n, psz_n)]

hdr = bytearray(raw[:psz_n])
struct.pack_into('<I', hdr, 8, len(new_k))

out = bytes(hdr) + new_kpages + raw_rpages
open(out_path, 'wb').write(out)
print(f'Wrote {out_path} ({len(out)} bytes), new_uefi_gz={len(new_uefi_gz)}, ios44_dtb={len(ios44_dtb)}, ramdisk_sz={rsz_n}')
