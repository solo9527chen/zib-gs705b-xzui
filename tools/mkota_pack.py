#!/usr/bin/env python3
"""mkota_pack.py - 生成 Actions/owl 平台官方 update.zip 升级包
用法:
  python mkota_pack.py out.zip rootfs.img:4[:name] [other.img:5[:name]] ...
  分区号 N 表示目标 /dev/nand0pN（1-based；条目里存 N-1）
已通过设备沙箱实测（update 工具解析/校验/写入全部通过）。

包格式（实测确认）:
  0x000  u32 magic 'PATO' (0x4F544150)
  0x03C  u32 条目数
  0x040+64*i  记录 i:
      +0x00 char name[32]
      +0x20 u8  type (0=普通分区, 1=bootloader)
      +0x21 u8  part (目标分区号-1)
      +0x24 u32 size_sectors (512B 单位)
      +0x28 u32 src_offset_sectors (镜像数据在包内的扇区偏移)
      +0x2C u32 crc (镜像所有 u32 小端累加和)
  0x7FC  u32 头部校验 = 前 0x7FC 字节按 u32 累加
  0x800 起为镜像数据，按扇区(512B)对齐
"""
import sys, struct, os

SECTOR = 512
HDR_SIZE = 0x800
MAX_ENTRIES = 30

def sum32(data: bytes) -> int:
    n = len(data) // 4
    return sum(struct.unpack('<%dI' % n, data[:n * 4])) & 0xFFFFFFFF

def build(items):
    """items: list of (name, part1based, image_bytes)"""
    if not items:
        raise SystemExit('no items')
    if len(items) > MAX_ENTRIES:
        raise SystemExit('too many items')
    hdr = bytearray(HDR_SIZE)
    hdr[0:4] = b'PATO'
    struct.pack_into('<I', hdr, 0x3C, len(items))
    blobs = []
    src_sector = HDR_SIZE // SECTOR
    for i, (name, part, data) in enumerate(items):
        if part < 1:
            raise SystemExit('bad partition')
        nb = name.encode('utf-8')
        if len(nb) >= 32:
            raise SystemExit('name too long: ' + name)
        pad = (-len(data)) % SECTOR
        blob = data + b'\x00' * pad
        sectors = len(blob) // SECTOR
        base = 0x40 + 64 * i
        hdr[base:base + len(nb)] = nb
        m = base + 0x20
        struct.pack_into('<B', hdr, m + 0, 0)
        struct.pack_into('<B', hdr, m + 1, part - 1)
        struct.pack_into('<I', hdr, m + 4, sectors)
        struct.pack_into('<I', hdr, m + 8, src_sector)
        struct.pack_into('<I', hdr, m + 12, sum32(blob))
        blobs.append(blob)
        src_sector += sectors
    struct.pack_into('<I', hdr, 0x7FC, sum32(hdr[:0x7FC]))
    return bytes(hdr) + b''.join(blobs)

def verify(path):
    d = open(path, 'rb').read()
    if d[0:4] != b'PATO':
        raise SystemExit('bad magic')
    count = struct.unpack_from('<I', d, 0x3C)[0]
    if struct.unpack_from('<I', d, 0x7FC)[0] != sum32(d[:0x7FC]):
        raise SystemExit('bad header crc')
    print('entries:', count)
    for i in range(count):
        base = 0x40 + 64 * i
        name = d[base:base + 32].split(b'\x00')[0].decode('utf-8', 'replace')
        m = base + 0x20
        t = d[m]; part = d[m + 1] + 1
        sectors = struct.unpack_from('<I', d, m + 4)[0]
        off = struct.unpack_from('<I', d, m + 8)[0]
        crc = struct.unpack_from('<I', d, m + 12)[0]
        blob = d[off * SECTOR: off * SECTOR + sectors * SECTOR]
        ok = sum32(blob) == crc
        print('  [%d] %-20s type=%d part=nand0p%d size=%dKB off=%d crc=%08x %s'
              % (i, name, t, part, sectors // 2, off, crc, 'OK' if ok else 'BAD'))
    print('total size:', len(d))

def main():
    if len(sys.argv) < 3:
        print(__doc__); sys.exit(1)
    out = sys.argv[1]
    items = []
    for spec in sys.argv[2:]:
        fields = spec.split(':')
        if len(fields) < 2:
            raise SystemExit('bad spec: ' + spec)
        path, part = fields[0], int(fields[1])
        name = fields[2] if len(fields) > 2 else os.path.basename(path)
        items.append((name, part, open(path, 'rb').read()))
    data = build(items)
    open(out, 'wb').write(data)
    print('written', out, len(data), 'bytes')
    verify(out)

if __name__ == '__main__':
    main()
