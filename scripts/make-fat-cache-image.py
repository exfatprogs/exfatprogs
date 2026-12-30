#!/usr/bin/env python3
# SPDX-License-Identifier: GPL-2.0-or-later
# Populate a fresh exFAT image with a deterministic fragmented workload for
# benchmarking the fsck FAT block cache.
#
# The image must have 512-byte sectors and 128 KiB clusters.  It contains
# 1280 one-GiB files split into 10 groups of 128 files.  In each group the
# files share a 1024-block (4 MiB) FAT region: every 1024-cluster FAT block
# holds eight consecutive clusters from each of the 128 files, and each file
# visits all 1024 blocks of its group before moving to the next group.  This
# gives a deterministic 1024-block working set for a direct-mapped cache.
import array
import mmap
import struct
import sys

N_FILES = 1280
FILES_PER_GROUP = 128
CLUSTERS_PER_FILE = 8192
BLOCK_CLUSTERS = 1024
EOF_CLUSTER = 0xFFFFFFFF


def name_hash_ascii(name):
    h = 0
    for ch in name.upper():
        c = ord(ch)
        h = ((h << 15) | (h >> 1)) & 0xFFFF
        h = (h + (c & 0xFF)) & 0xFFFF
        h = ((h << 15) | (h >> 1)) & 0xFFFF
        h = (h + (c >> 8)) & 0xFFFF
    return h


def dentry_checksum(dset):
    c = 0
    for idx in range(len(dset) // 32):
        e = dset[idx * 32:(idx + 1) * 32]
        for i in (0, 1):
            c = ((c << 15) | (c >> 1)) & 0xFFFF
            c = (c + e[i]) & 0xFFFF
        start = 4 if idx == 0 else 2
        for i in range(start, 32):
            c = ((c << 15) | (c >> 1)) & 0xFFFF
            c = (c + e[i]) & 0xFFFF
    return c


def make_file_dentry_set(name, start_clu, size):
    assert len(name) <= 15
    file_e = bytearray(32)
    file_e[0] = 0x85  # file directory entry
    file_e[1] = 2     # stream extension + one name entry
    struct.pack_into('<H', file_e, 4, 0x20)  # archive attribute
    date = ((2020 - 1980) << 9) | (1 << 5) | 1
    for time_off, date_off in ((8, 10), (12, 14), (16, 18)):
        struct.pack_into('<H', file_e, time_off, 0)
        struct.pack_into('<H', file_e, date_off, date)
    file_e[22] = file_e[23] = file_e[24] = 0x80

    stream_e = bytearray(32)
    stream_e[0] = 0xC0  # stream extension entry
    stream_e[1] = 0x01  # allocation possible, FAT chain used
    stream_e[3] = len(name)
    struct.pack_into('<H', stream_e, 4, name_hash_ascii(name))
    struct.pack_into('<Q', stream_e, 8, size)
    struct.pack_into('<I', stream_e, 20, start_clu)
    struct.pack_into('<Q', stream_e, 24, size)

    name_e = bytearray(32)
    name_e[0] = 0xC1  # file name entry
    enc = name.upper().encode('utf-16le')
    name_e[2:2 + len(enc)] = enc

    dset = bytearray(file_e + stream_e + name_e)
    struct.pack_into('<H', dset, 2, dentry_checksum(dset))
    return bytes(dset)


def set_bit_range(buf, first, last):
    b0, r0 = divmod(first, 8)
    b1, r1 = divmod(last, 8)
    if b0 == b1:
        buf[b0] |= (((1 << (r1 - r0 + 1)) - 1) << r0) & 0xFF
        return
    buf[b0] |= (0xFF << r0) & 0xFF
    if b1 > b0 + 1:
        buf[b0 + 1:b1] = b'\xff' * (b1 - b0 - 1)
    buf[b1] |= (1 << (r1 + 1)) - 1


def main(path):
    with open(path, 'r+b') as f:
        bs = f.read(512)
        sector_size = 1 << bs[108]
        sector_bits = bs[108]
        cluster_size = sector_size << bs[109]
        fat_off, fat_len, clu_off, clu_count, root_clu = \
            struct.unpack_from('<IIIII', bs, 80)
        if sector_size != 512 or cluster_size != 131072:
            raise SystemExit('expected 512-byte sectors and 128 KiB clusters')
        if bs[110] != 1:
            raise SystemExit('expected one FAT')

        fat_bytes = fat_len * sector_size
        data_start = 20
        n_groups = (N_FILES + FILES_PER_GROUP - 1) // FILES_PER_GROUP
        group_clusters = FILES_PER_GROUP * CLUSTERS_PER_FILE
        total_data = N_FILES * CLUSTERS_PER_FILE
        if group_clusters != BLOCK_CLUSTERS * BLOCK_CLUSTERS:
            raise SystemExit('invalid group geometry')
        if data_start + total_data > clu_count + 2:
            raise SystemExit('workload does not fit in image')

        # Write FAT chains straight into the FAT area.
        fat_mm = mmap.mmap(f.fileno(), fat_bytes, offset=fat_off * sector_size)
        try:
            for g in range(n_groups):
                base = data_start + g * group_clusters
                entries = array.array('I', [0]) * group_clusters
                for b in range(BLOCK_CLUSTERS):
                    b_off = b * BLOCK_CLUSTERS
                    next_b = (b + 1) * BLOCK_CLUSTERS \
                        if b + 1 < BLOCK_CLUSTERS else None
                    for i in range(FILES_PER_GROUP):
                        pos = b_off + i * 8
                        for k in range(7):
                            entries[pos + k] = base + pos + k + 1
                        entries[pos + 7] = base + next_b + i * 8 \
                            if next_b is not None else EOF_CLUSTER
                if sys.byteorder != 'little':
                    entries.byteswap()
                raw = entries.tobytes()
                off = base * 4
                fat_mm[off:off + len(raw)] = raw
            fat_mm.flush()
        finally:
            fat_mm.close()

        # Mark clusters 2..(data_start + total_data - 1) allocated.
        bitmap_size = (clu_count + 7) // 8
        f.seek(clu_off * sector_size)
        bitmap = bytearray(f.read(bitmap_size))
        set_bit_range(bitmap, 0, data_start + total_data - 3)
        f.seek(clu_off * sector_size)
        f.write(bitmap)

        # Append three dentries per file to the root directory.
        root_off = clu_off * sector_size + (root_clu - 2) * cluster_size
        f.seek(root_off)
        root = bytearray(f.read(cluster_size))
        off = 0
        while off < len(root) and root[off] != 0:
            off += 32
        file_size = CLUSTERS_PER_FILE * cluster_size
        for idx in range(N_FILES):
            g, j = divmod(idx, FILES_PER_GROUP)
            start = data_start + g * group_clusters + j * 8
            dset = make_file_dentry_set('F%04d.BIN' % idx, start, file_size)
            if off + len(dset) > len(root):
                raise SystemExit('root directory is full')
            root[off:off + len(dset)] = dset
            off += len(dset)
        f.seek(root_off)
        f.write(root)

    print('populated %d files, %d data clusters, %d root dentries' %
          (N_FILES, total_data, off // 32))


if __name__ == '__main__':
    if len(sys.argv) != 2:
        raise SystemExit('usage: %s IMAGE' % sys.argv[0])
    main(sys.argv[1])
