# PS4 package (PKG, magic "\x7fCNT") reader: lists and extracts the files of its PFS image.
#
# A Python port of lib/ps4pkg.js of peggle2-nx-installer (ChanseyIsTheBest, GPL-3.0), itself a port of peggle2-nx's
# ps4pfs.py. Only fake-signed packages can be read (no console keys are used):
#   - the PFS key comes from the package's content ID and a passcode (all zeros by default):
#     EKPFS = SHA-256(SHA-256(be32 1) | SHA-256(content ID padded to 48 bytes) | passcode), then
#     HMAC-SHA-256(EKPFS, le32 1 | the PFS header's seed) gives the XTS tweak key and data key;
#   - the outer PFS is AES-128-XTS encrypted in 4 KB sectors (its first 64 KB, the header, are plain);
#   - its pfs_image.dat is the inner PFS, compressed in zlib blocks (PFSC);
#   - inodes are 32 or 64 bit, signed or not, with contiguous blocks or direct/indirect block lists.
#
# Usage:
#   python -P -E tools/ps4_dlc/ps4pfs.py info <package.pkg>
#   python -P -E tools/ps4_dlc/ps4pfs.py list <package.pkg>
#   python -P -E tools/ps4_dlc/ps4pfs.py extract <package.pkg> <path inside> <output file>
#
# Needs the "cryptography" package (pip install cryptography).
#
# This file is part of Peggle 2 recompiled, licensed under the GNU General Public License v3.0 (see LICENSE).

import hashlib
import hmac
import struct
import sys
import zlib

from cryptography.hazmat.primitives.ciphers import Cipher, algorithms, modes

PKG_MAGIC = 0x7F434E54
PFS_MAGIC = 20130315
PFSC_MAGIC = 0x43534650  # "PFSC"
SECTOR = 0x1000
PLAIN_SECTORS = 16
ZERO_PASSCODE = '0' * 32
DIR = 0x4000


def le16(b, o): return struct.unpack_from('<H', b, o)[0]
def le32(b, o): return struct.unpack_from('<I', b, o)[0]
def lei32(b, o): return struct.unpack_from('<i', b, o)[0]
def le64(b, o): return struct.unpack_from('<Q', b, o)[0]
def lei64(b, o): return struct.unpack_from('<q', b, o)[0]
def be32(b, o): return struct.unpack_from('>I', b, o)[0]
def be64(b, o): return struct.unpack_from('>Q', b, o)[0]


def parse_sfo(b):
    if len(b) < 0x14 or le32(b, 0) != 0x46535000:
        return {}
    key_table, data_table, count = le32(b, 8), le32(b, 12), le32(b, 16)
    out = {}
    for i in range(count):
        e = 0x14 + i * 16
        if e + 16 > len(b):
            break
        ko = key_table + le16(b, e)
        key = b[ko:b.index(b'\0', ko)].decode('ascii', 'replace')
        fmt, length, at = le16(b, e + 2), le32(b, e + 4), data_table + le32(b, e + 12)
        if at + length > len(b):
            continue
        out[key] = le32(b, at) if fmt == 0x0404 else b[at:at + length].rstrip(b'\0').decode('utf-8', 'replace')
    return out


class Package:
    def __init__(self, path, passcode=ZERO_PASSCODE):
        self.f = open(path, 'rb')
        self.f.seek(0, 2)
        self.size = self.f.tell()
        head = self.read(0, 0x1000)
        if len(head) < 0x1000 or be32(head, 0) != PKG_MAGIC:
            raise ValueError(f'{path}: not a PS4 package')
        count, table = be32(head, 0x10), be32(head, 0x18)
        self.content_id = head[0x40:0x40 + 36].decode('ascii')
        self.drm_type, self.content_type, self.content_flags = struct.unpack_from('>III', head, 0x70)
        self.pfs_offset, self.pfs_size = be64(head, 0x410), be64(head, 0x418)
        self.package_size = be64(head, 0x430)
        self.sfo = {}
        t = self.read(table, count * 32)
        for i in range(count):
            eid, flags1, flags2, off, size = be32(t, i * 32), be32(t, i * 32 + 8), be32(t, i * 32 + 12), be32(t, i * 32 + 16), be32(t, i * 32 + 20)
            if eid == 0x1000 and not (flags1 >> 31) and size < 0x100000:
                self.sfo = parse_sfo(self.read(off, size))
        if self.size < self.package_size:
            raise ValueError(f'{path}: the package is incomplete ({self.size} of {self.package_size} bytes)')
        pfs_head = self.read(self.pfs_offset, 0x400)
        if not self.pfs_size or le64(pfs_head, 8) != PFS_MAGIC:
            raise ValueError(f'{path}: the package has no PFS image')
        if le16(pfs_head, 0x1C) & 4:
            ekpfs = hashlib.sha256(hashlib.sha256(b'\0\0\0\1').digest() +
                                   hashlib.sha256(self.content_id.encode('ascii').ljust(48, b'\0')).digest() +
                                   passcode.encode('ascii')).digest()
            digest = hmac.new(ekpfs, b'\1\0\0\0' + pfs_head[0x370:0x380], hashlib.sha256).digest()
            image = XtsImage(self, self.pfs_offset, self.pfs_size, tweak_key=digest[:16], data_key=digest[16:32])
        else:
            image = PlainImage(self, self.pfs_offset, self.pfs_size)
        self.outer = Pfs(image)
        try:
            outer_files = self.outer.files()
        except Exception as e:
            raise ValueError(f'{path}: the PFS image does not decrypt with the passcode (not a fake-signed package?): {e}')
        if 'pfs_image.dat' not in outer_files:
            raise ValueError(f'{path}: the package has no pfs_image.dat')
        self.inner = Pfs(open_pfs_file(self.outer, outer_files['pfs_image.dat'], head_only=True))
        if self.inner.encrypted:
            raise ValueError(f'{path}: the inner PFS image is encrypted (not supported)')
        self.files = {p: i for p, i in sorted(self.inner.files().items())}

    def read(self, offset, length):
        self.f.seek(offset)
        return self.f.read(length)

    def open(self, path):
        path = path.replace('\\', '/').lstrip('/')
        name = path if path in self.files else next((p for p in self.files if p.lower() == path.lower()), None)
        if name is None:
            raise KeyError(f'{path} is not in the package')
        return open_pfs_file(self.inner, self.files[name], head_only=False)


class PlainImage:
    def __init__(self, pkg, base, size):
        self.pkg, self.base, self.size = pkg, base, size

    def read(self, offset, length):
        length = min(length, self.size - offset)
        return self.pkg.read(self.base + offset, length) if length > 0 else b''


class XtsImage:
    def __init__(self, pkg, base, size, tweak_key, data_key):
        self.pkg, self.base, self.size = pkg, base, size
        self.key = data_key + tweak_key   # XTS: the data key, then the tweak key

    def read(self, offset, length):
        length = min(length, self.size - offset)
        if length <= 0:
            return b''
        first, end = offset // SECTOR, -(-(offset + length) // SECTOR)
        raw = self.pkg.read(self.base + first * SECTOR, (end - first) * SECTOR).ljust((end - first) * SECTOR, b'\0')
        out = bytearray(raw)
        for s in range(max(first, PLAIN_SECTORS), end):
            at = (s - first) * SECTOR
            d = Cipher(algorithms.AES(self.key), modes.XTS(s.to_bytes(16, 'little'))).decryptor()
            out[at:at + SECTOR] = d.update(raw[at:at + SECTOR]) + d.finalize()
        start = offset - first * SECTOR
        return bytes(out[start:start + length])


class FileImage:
    def __init__(self, pfs, inode):
        self.pfs, self.inode, self.size = pfs, inode, inode['size']

    def read(self, offset, length):
        return self.pfs.read_file(self.inode, offset, length)


class PfscImage:
    def __init__(self, img):
        h = img.read(0, 0x30)
        if len(h) < 0x30 or le32(h, 0) != PFSC_MAGIC:
            raise ValueError('not a PFSC image')
        self.img = img
        self.block_size, self.size = le64(h, 0x10), le64(h, 0x28)
        count = -(-self.size // self.block_size)
        table = img.read(le64(h, 0x18), 8 * (count + 1))
        self.offsets = struct.unpack_from(f'<{count + 1}Q', table)
        self.cache = {}

    def block(self, b):
        if b in self.cache:
            return self.cache[b]
        lo, hi = self.offsets[b], self.offsets[b + 1]
        if hi == lo or hi - lo > self.block_size:
            data = bytes(self.block_size)   # not stored: zeros
        else:
            src = self.img.read(lo, hi - lo)
            data = src if len(src) == self.block_size else zlib.decompress(src)
        if len(self.cache) > 64:
            self.cache.clear()
        self.cache[b] = data
        return data

    def read(self, offset, length):
        end = min(offset + length, self.size)
        out = bytearray()
        bs = self.block_size
        for b in range(offset // bs, -(-end // bs)):
            data = self.block(b)
            out += data[max(offset, b * bs) - b * bs:min(end, b * bs + bs) - b * bs]
        return bytes(out)


class Pfs:
    def __init__(self, img):
        h = img.read(0, 0x400)
        if len(h) < 0x400 or le64(h, 8) != PFS_MAGIC:
            raise ValueError('not a PFS image')
        self.img = img
        mode = le16(h, 0x1C)
        self.block_size, self.inode_count = le32(h, 0x20), le64(h, 0x30)
        inode_blocks, self.superroot = le64(h, 0x40), le64(h, 0x48)
        self.signed, self.is64, self.encrypted = bool(mode & 1), bool(mode & 2), bool(mode & 4)
        self.ptr_size = 8 if self.is64 else 4
        self.sig_size = 32 if self.signed else 0
        inode_size = (0x68 if self.is64 else 0x64) + 17 * (self.sig_size + self.ptr_size)
        per_block = self.block_size // inode_size
        if self.inode_count > per_block * inode_blocks or self.superroot >= self.inode_count:
            raise ValueError('the PFS header is damaged')
        raw = img.read(self.block_size, self.block_size * inode_blocks)
        self.inodes = []
        for n in range(self.inode_count):
            o = (n // per_block) * self.block_size + (n % per_block) * inode_size
            ptrs, p = [], o + (0x68 if self.is64 else 0x64)
            for _ in range(17):
                p += self.sig_size
                ptrs.append(lei64(raw, p) if self.is64 else lei32(raw, p))
                p += self.ptr_size
            self.inodes.append({'index': n, 'mode': le16(raw, o), 'flags': le32(raw, o + 4), 'size': le64(raw, o + 8),
                                'db': ptrs[:12], 'ib': ptrs[12:], 'runs': None})

    def pointers(self, block):
        raw = self.img.read(block * self.block_size, self.block_size)
        step = self.sig_size + self.ptr_size
        return [(lei64(raw, p) if self.is64 else lei32(raw, p)) for p in range(self.sig_size, len(raw) - self.ptr_size + 1, step)]

    def runs(self, inode):
        if inode['runs'] is not None:
            return inode['runs']
        count = -(-inode['size'] // self.block_size)
        if count <= 1 or inode['db'][1] == -1:
            runs = [(0, inode['db'][0], max(count, 1))]
        else:
            lst = inode['db'][:min(12, count)]
            if count > 12:
                lst += self.pointers(inode['ib'][0])
                if len(lst) < count:
                    per = self.block_size // (self.sig_size + self.ptr_size)
                    for b in self.pointers(inode['ib'][1])[:-(-(count - len(lst)) // per)]:
                        lst += self.pointers(b)
                if len(lst) < count:
                    raise ValueError('files this large (triple indirect blocks) are not supported')
            runs = []
            for i in range(count):
                if runs and runs[-1][1] + runs[-1][2] == lst[i]:
                    runs[-1] = (runs[-1][0], runs[-1][1], runs[-1][2] + 1)
                else:
                    runs.append((i, lst[i], 1))
        inode['runs'] = runs
        return runs

    def read_file(self, inode, offset, length):
        length = min(length, inode['size'] - offset)
        if length <= 0:
            return b''
        runs, bs = self.runs(inode), self.block_size
        out = bytearray()
        at = 0
        while at < length:
            pos = offset + at
            block = pos // bs
            run = next(r for r in reversed(runs) if r[0] <= block)
            n = min(length - at, (run[0] + run[2]) * bs - pos)
            if n <= 0:
                raise ValueError('the PFS image is damaged')
            where = (run[1] + block - run[0]) * bs + (pos - block * bs)
            data = self.img.read(where, n)
            if len(data) < n:
                raise ValueError('the PFS image is truncated')
            out += data
            at += n
        return bytes(out)

    def read_dir(self, inode):
        raw = self.read_file(inode, 0, inode['size'])
        entries = []
        for b in range(0, len(raw), self.block_size):
            end = min(len(raw), b + self.block_size)
            p = b
            while p + 16 <= end:
                index, typ, name_len, entry_size = struct.unpack_from('<IIII', raw, p)
                if not entry_size:
                    break
                entries.append((raw[p + 16:p + 16 + name_len].decode('utf-8', 'replace'), index, typ))
                p += entry_size
        return entries

    def files(self):
        root = self.inodes[self.superroot]
        if (root['mode'] & 0xF000) != DIR:
            raise ValueError('the PFS root is not a folder')
        uroot = next((e for e in self.read_dir(root) if e[0] == 'uroot'), None)
        out, seen = {}, set()

        def walk(d, prefix):
            if d['index'] in seen:
                raise ValueError('a PFS folder contains itself')
            seen.add(d['index'])
            for name, index, typ in self.read_dir(d):
                if typ in (4, 5):
                    continue
                if typ == 3:
                    walk(self.inodes[index], prefix + name + '/')
                else:
                    out[prefix + name] = self.inodes[index]
        walk(self.inodes[uroot[1]] if uroot else root, '')
        return out


def open_pfs_file(pfs, inode, head_only):
    img = FileImage(pfs, inode)
    if (head_only or inode['flags'] & 1) and inode['size'] >= 0x30 and le32(img.read(0, 4), 0) == PFSC_MAGIC:
        return PfscImage(img)
    return img


def main(argv):
    if len(argv) < 3 or argv[1] not in ('info', 'list', 'extract') or (argv[1] == 'extract' and len(argv) != 5):
        print(__doc__ if __doc__ else 'usage: ps4pfs.py info|list <pkg> | extract <pkg> <path inside> <output file>')
        return 2
    pkg = Package(argv[2])
    if argv[1] == 'info':
        print(f'content ID {pkg.content_id}, content type {pkg.content_type:#x}, DRM {pkg.drm_type:#x}')
        for k in ('TITLE', 'TITLE_ID', 'CATEGORY', 'APP_VER', 'VERSION'):
            if k in pkg.sfo:
                print(f'  {k}: {pkg.sfo[k]}')
        print(f'  {len(pkg.files)} files')
    elif argv[1] == 'list':
        for p, inode in pkg.files.items():
            print(f'{inode["size"]:>14}  {p}')
    else:
        src = pkg.open(argv[3])
        chunk = 16 << 20
        with open(argv[4], 'wb') as o:
            for at in range(0, src.size, chunk):
                o.write(src.read(at, min(chunk, src.size - at)))
                print(f'\r{argv[3]}: {min(at + chunk, src.size) / src.size * 100:5.1f}%', end='', flush=True)
        print(f'\n{argv[3]}: {src.size} bytes written to {argv[4]}')
    return 0


if __name__ == '__main__':
    sys.exit(main(sys.argv))
