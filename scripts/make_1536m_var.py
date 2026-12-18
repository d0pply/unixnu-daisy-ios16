import os, re, zlib, struct

xnu = os.path.expanduser('~/iosplayground/UniXNU/out/daisy/ios-16.7.16-20H392/daisy/tree/.cache/xnu-work')
p_hdr = f'{xnu}/bsd/dev/daisy_var_image.h'
s = open(p_hdr, 'r').read()
bs = bytes(int(x, 16) for x in re.findall(r'0x([0-9a-fA-F]{2})', s))
old_raw = zlib.decompress(bs)
assert len(old_raw) == 384 * 1024 * 1024

OLD_BLKS = 98304
NEW_BLKS = 393216          # 1536 MiB (1.5 GiB)
NEW_SIZE = NEW_BLKS * 4096 # 0x60000000
ALLOC_START = 6000
OLD_ALLOC_BLKS = 3
NEW_ALLOC_BLKS = NEW_BLKS // (8 * 4096) # 12 blocks = 49152 bytes
assert NEW_ALLOC_BLKS == 12

# Start with 1.5 GiB zero buffer, copy first 32 MiB (contains headers, ext, attr, cat, alloc bitmap)
raw = bytearray(NEW_SIZE)
raw[:32 * 1024 * 1024] = old_raw[:32 * 1024 * 1024]

# Update allocation bitmap at block 6000 (12 blocks = 49152 bytes)
bm_off = ALLOC_START * 4096
def set_bit(b, val):
    idx = bm_off + (b >> 3)
    mask = 1 << (7 - (b & 7))
    if val:
        raw[idx] |= mask
    else:
        raw[idx] &= ~mask

# Clear old alt-header block 98303, set new alt-header block 393215, and mark new bitmap blocks 6003..6011
set_bit(OLD_BLKS - 1, 0)
set_bit(NEW_BLKS - 1, 1)
for b in range(ALLOC_START + OLD_ALLOC_BLKS, ALLOC_START + NEW_ALLOC_BLKS):
    set_bit(b, 1)

# Count exact used bits in bitmap
ones = sum(bin(byte).count('1') for byte in raw[bm_off : bm_off + NEW_ALLOC_BLKS * 4096])
new_free = NEW_BLKS - ones
print(f'HFSX 1.5 GiB: totalBlks={NEW_BLKS}, usedBlks={ones}, freeBlks={new_free}')
assert ones == 773 + (NEW_ALLOC_BLKS - OLD_ALLOC_BLKS), f'unexpected used count: {ones}'

# Update Volume Header (offset 1024) and Alternate Volume Header (offset NEW_SIZE - 1024)
vh = bytearray(raw[1024 : 1024 + 512])
struct.pack_into('>II', vh, 44, NEW_BLKS, new_free)
# allocationFile HFSPlusForkData at offset 112: logicalSize(8), clumpSize(4), totalBlocks(4), ext0.start(4), ext0.count(4)
struct.pack_into('>QIIII', vh, 112, NEW_ALLOC_BLKS * 4096, NEW_ALLOC_BLKS * 4096, NEW_ALLOC_BLKS, ALLOC_START, NEW_ALLOC_BLKS)
raw[1024 : 1024 + 512] = vh
raw[NEW_SIZE - 1024 : NEW_SIZE - 512] = vh

# Compress with zlib (fast level 6 is tiny for zeros, ~1.5 MB)
z = zlib.compress(bytes(raw), 6)
print(f'Compressed 1.5 GiB HFSX -> {len(z)} bytes')

# Write new daisy_var_image.h
lines = [
    '/* Auto-generated 1536 MiB (1.5 GiB) empty case-sensitive HFS+ (HFSX) image (zlib) */',
    f'#define DAISY_VAR_RAW_SIZE ({NEW_SIZE}u)',
    f'static const unsigned int daisy_var_hfs_z_len = {len(z)}u;',
    'static const unsigned char daisy_var_hfs_z[] = {',
]
for i in range(0, len(z), 16):
    chunk = z[i:i+16]
    lines.append('    ' + ', '.join(f'0x{b:02x}' for b in chunk) + ',')
lines.append('};')
open(p_hdr, 'w').write('\n'.join(lines) + '\n')
print('Wrote new 1.5 GiB daisy_var_image.h')

# Patch vince_mmc.c: DAISY_VAR_NSECT 0x00C0000ULL (384 MiB) -> 0x0300000ULL (1536 MiB)
p_mmc = f'{xnu}/bsd/dev/vince_mmc.c'
sm = open(p_mmc, 'r').read()
assert '#define DAISY_VAR_NSECT  0x00C0000ULL' in sm
sm = sm.replace('#define DAISY_VAR_NSECT  0x00C0000ULL /* 384 MiB (786432 * 512B sectors) */',
                '#define DAISY_VAR_NSECT  0x0300000ULL /* 1536 MiB (3145728 * 512B sectors) */', 1)
sm = sm.replace('384 MiB, read-write', '1536 MiB, read-write', 1)
open(p_mmc, 'w').write(sm)
print('Patched vince_mmc.c to 1536 MiB')

# Patch daisy_var.c: check totalBlocks == 393216 and zero bitmap chunks 187..190 on format
p_var = f'{xnu}/bsd/dev/daisy_var.c'
sv = open(p_var, 'r').read()
old_chk = 'bool low_space = (free_blks < 8192u);          /* < 32 MiB free */'
new_chk = '''uint32_t total_blks = ((uint32_t)hdr[1068] << 24) | ((uint32_t)hdr[1069] << 16) |
			                      ((uint32_t)hdr[1070] << 8)  | (uint32_t)hdr[1071];
			bool low_space = (free_blks < 8192u) || (total_blks != (DAISY_VAR_RAW_SIZE / 4096u));'''
assert old_chk in sv, 'low_space target not found'
sv = sv.replace(old_chk, new_chk, 1)

old_nw = 'bool need_write = (chunk_idx < 64 || chunk_idx >= total_chunks - 2);'
new_nw = 'bool need_write = (chunk_idx < 64 || (chunk_idx >= 187 && chunk_idx <= 190) || chunk_idx >= total_chunks - 2);'
assert old_nw in sv, 'need_write target not found'
sv = sv.replace(old_nw, new_nw, 1)
sv = sv.replace('384 MiB HFSX', '1536 MiB HFSX').replace('384 MiB HFS+', '1536 MiB HFS+')
open(p_var, 'w').write(sv)
print('Patched daisy_var.c to 1536 MiB')
