#!/usr/bin/env python3
"""Build and check the LVM Fixture images (test/vm/README.md, "LVM fixture images").

Run in the devcontainer (it needs e2fsprogs, fdisk and xz), from anywhere in
the repository, as an ordinary user:

    test/vm/fixtures/lvm/lvm-fixtures.py build  [FIXTURE...]  # build, write the images, records and Manifests
    test/vm/fixtures/lvm/lvm-fixtures.py verify [FIXTURE...]  # rebuild; must be byte-identical to the committed files
    test/vm/fixtures/lvm/lvm-fixtures.py vm-compare FIXTURE RESULTS
                                        # compare what real LVM saw in the Validation VM with the record

Each Fixture image is one LVM2 physical volume, or a disk image holding one
in a partition. The script writes everything LVM itself would write: the
label (LABELONE, LVM2 001) with the physical volume header, the metadata area
header and the volume group's text metadata, all from a fixed description and
a fixed seed. The logical volumes' content is placed at their extents: an
ext4 file system that mkfs.ext4 and debugfs build without mounting, or, for
the XFS volume, the committed XFS Fixture image v5 (test/vm/fixtures/xfs/).
Nothing is mounted and nothing needs root, so the real LVM tools can't be
used here (they need block devices; the devcontainer has no loop devices or
device-mapper). The Validation VM checks the images with them instead
(vm-compare). A rebuild is byte-identical, which `verify` checks.

`build --out DIR` writes somewhere else than the committed directory, and
`--break one-extent-off` places the first segment of the fixture's first
volume that holds a file system one extent further on (or back, where
further on would leave the physical volume), while the record keeps the
intended content hash: a deliberately wrong generator output that
the VM cross-check must catch.
"""

import argparse
import hashlib
import os
import re
import shutil
import struct
import subprocess
import sys
import tempfile
import zlib

HERE = os.path.dirname(os.path.abspath(__file__))
REPO = os.path.abspath(os.path.join(HERE, '..', '..', '..', '..'))
SELF = os.path.relpath(os.path.abspath(__file__), REPO)
XFS_FIXTURES = os.path.join(HERE, '..', 'xfs')
HARNESS = os.path.join(REPO, 'build', 'vm-tools', 'tsk-harness')
COMPARE = os.path.join(REPO, 'build', 'vm-tools', 'compare-manifests')
MANIFEST_MK = os.path.join(REPO, 'test', 'vm', 'manifest', 'manifest.mk')

SEED = 'tsk-lvm-fixtures-65'
SECTOR = 512
KIB = 1024
MIB = 1024 * KIB
EXTENT = 1 * MIB                 # extent size of every fixture volume group
PE_START = 1 * MIB               # first physical extent, as pvcreate aligns it
MDA_START = 4096                 # metadata area: from here to PE_START
MDA_SIZE = PE_START - MDA_START
MDA_TEXT_OFFSET = 512            # metadata text, relative to MDA_START
LVM_CRC_INIT = 0xf597a6cf        # INITIAL_CRC (lvm2 lib/misc/crc.h)
FMTT_MAGIC = b' LVM2 x[5A%r0N*>'
CREATION_TIME = 1700000000       # every volume and the metadata
CREATION_HOST = 'tsk-fixtures'
FAKE_TIME = '1700000000'         # E2FSPROGS_FAKE_TIME for mkfs.ext4/debugfs
RECORD_HEADER = '#tsk-lvm-fixture v1'


class Fail(Exception):
    pass


# --- Deterministic values -------------------------------------------------

def derive(*parts):
    """32 bytes derived from the seed and the parts."""
    return hashlib.sha256(('\0'.join((SEED,) + parts)).encode()).digest()


ID_CHARS = 'abcdefghijklmnopqrstuvwxyzABCDEFGHIJKLMNOPQRSTUVWXYZ0123456789'


def lvm_id(*parts):
    """A 32-character LVM identifier (as on disk in the label)."""
    return ''.join(ID_CHARS[b % len(ID_CHARS)] for b in derive('id', *parts))


def dashed(ident):
    """An identifier as the metadata text writes it: 6-4-4-4-4-4-6."""
    cuts = [6, 4, 4, 4, 4, 4, 6]
    out, i = [], 0
    for n in cuts:
        out.append(ident[i:i + n])
        i += n
    return '-'.join(out)


def uuid_of(*parts):
    """An RFC 4122 style UUID string, for mkfs.ext4 -U and the GPT."""
    b = bytearray(derive('uuid', *parts)[:16])
    b[6] = (b[6] & 0x0f) | 0x40
    b[8] = (b[8] & 0x3f) | 0x80
    h = b.hex()
    return '%s-%s-%s-%s-%s' % (h[:8], h[8:12], h[12:16], h[16:20], h[20:])


def stamped(tag, n):
    """n bytes of file content: every 4 KiB block starts with a line naming
    the tag and the block, and is otherwise filled with '.'. Different in
    every block, so a misplaced extent or stripe changes the content, yet
    xz compresses it to almost nothing."""
    out = bytearray()
    block = 0
    while len(out) < n:
        line = ('%s block %d\n' % (tag, block)).encode()
        out += line + b'.' * (4096 - len(line))
        block += 1
    return bytes(out[:n])


def lvm_crc(data, initial=LVM_CRC_INIT):
    """lvm2's calc_crc: CRC-32 (reflected, polynomial 0xEDB88320) from
    `initial`, with no final inversion. zlib.crc32 inverts on entry and on
    exit, so invert around it."""
    return zlib.crc32(data, initial ^ 0xffffffff) ^ 0xffffffff


# --- The description ------------------------------------------------------

class Ext4:
    """An ext4 file system of the volume's size, with a small fixed tree."""

    def __init__(self, big_fraction=0.6):
        self.big_fraction = big_fraction


class XfsFixture:
    """The committed XFS Fixture image `variant` as the volume's content."""

    def __init__(self, variant):
        self.variant = variant


class Seg:
    """A linear (one area) or striped segment: `areas` is a list of
    (pv name, first physical extent), extent_count the segment's length in
    logical extents."""

    def __init__(self, start, count, areas, stripe_size=None):
        self.start = start
        self.count = count
        self.areas = areas
        self.stripe_size = stripe_size  # bytes, striped segments only


class LV:
    def __init__(self, name, segs=None, content=None, visible=True, kind='striped',
                 extra=None, size_extents=None):
        self.name = name
        self.segs = segs or []
        self.content = content
        self.visible = visible
        self.kind = kind        # segment type: striped, thin-pool, thin
        self.extra = extra or []  # thin-pool/thin segment fields, in order
        self.size_extents = size_extents

    @property
    def extents(self):
        if self.size_extents is not None:
            return self.size_extents
        return sum(s.count for s in self.segs)

    @property
    def size(self):
        return self.extents * EXTENT

    @property
    def openable(self):
        """Every segment linear or striped (the brief's rule; all PVs of a
        fixture are present)."""
        return self.kind == 'striped' and bool(self.segs)

    @property
    def type_name(self):
        if self.kind != 'striped':
            return self.kind
        if any(len(s.areas) > 1 for s in self.segs):
            return 'striped'
        return 'linear'


class PV:
    def __init__(self, name, image, pe_count, offset=0, mda=True):
        self.name = name
        self.image = image      # file name of the Fixture image holding it
        self.pe_count = pe_count
        self.offset = offset    # byte offset of the PV in its image
        self.mda = mda          # has a metadata area

    @property
    def size(self):
        return PE_START + self.pe_count * EXTENT


class Image:
    def __init__(self, name, size, partition=None):
        self.name = name
        self.size = size
        self.partition = partition  # (start, size) in bytes of a GPT partition


class Fixture:
    def __init__(self, name, vg, pvs, lvs, images, note, mda='plain'):
        self.name = name
        self.vg = vg
        self.pvs = pvs
        self.lvs = lvs
        self.images = images
        self.note = note
        # How the metadata area holds the text (mda_area): 'plain', one
        # copy right after the header; 'wrap', the text starts in the last
        # sector of the area and goes on after the header; 'stale', an
        # older copy (seqno 1, the first volume only) comes first and the
        # current one (seqno 2) after it.
        self.mda = mda

    def pv(self, name):
        return next(p for p in self.pvs if p.name == name)


def thin_pool_lvs(pool_pe, data_extents, meta_pe, spare_pe, virtual_extents, pv='pv0'):
    """A thin pool `pool` with its hidden data and metadata volumes, the
    pool metadata spare, and one thin volume `thin`, in the order lvcreate
    writes them (pool and thin first, then the hidden volumes)."""
    return [
        LV('pool', kind='thin-pool', size_extents=data_extents, extra=[
            'metadata = "pool_tmeta"', 'pool = "pool_tdata"', 'transaction_id = 1',
            'chunk_size = 128', 'discards = "passdown"', 'zero_new_blocks = 1']),
        LV('thin', kind='thin', size_extents=virtual_extents, extra=[
            'thin_pool = "pool"', 'transaction_id = 0', 'device_id = 1']),
        LV('lvol0_pmspare', [Seg(0, 1, [(pv, spare_pe)])], visible=False),
        LV('pool_tmeta', [Seg(0, 1, [(pv, meta_pe)])], visible=False),
        LV('pool_tdata', [Seg(0, data_extents, [(pv, pool_pe)])], visible=False),
    ]


def fixtures():
    gpt_start = 2 * MIB  # not 1 MiB, so it can't be confused with pe_start
    return [
        Fixture('single', 'tsk_single',
                [PV('pv0', 'single.img', 320 + 16)],
                [LV('xfs', [Seg(0, 320, [('pv0', 0)])], XfsFixture('v5')),
                 LV('ext4', [Seg(0, 16, [('pv0', 320)])], Ext4())],
                [Image('single.img', PE_START + 336 * EXTENT)],
                'one physical volume on a whole disk: a single-segment XFS volume '
                '(the XFS Fixture image v5) and an ext4 volume'),
        Fixture('segments', 'tsk_segments',
                [PV('pv0', 'segments.img', 24)],
                [LV('scattered', [Seg(0, 4, [('pv0', 16)]), Seg(4, 4, [('pv0', 2)]),
                                  Seg(8, 4, [('pv0', 20)]), Seg(12, 4, [('pv0', 8)])], Ext4())],
                [Image('segments.img', PE_START + 24 * EXTENT)],
                'a volume of four linear segments, out of order on disk, with gaps'),
        Fixture('spanning', 'tsk_spanning',
                [PV('pv0', 'spanning-pv0.img', 16), PV('pv1', 'spanning-pv1.img', 16)],
                [LV('onpv0', [Seg(0, 8, [('pv0', 0)])], Ext4()),
                 LV('span', [Seg(0, 8, [('pv0', 8)]), Seg(8, 8, [('pv1', 0)])], Ext4()),
                 LV('onpv1', [Seg(0, 8, [('pv1', 8)])], Ext4())],
                [Image('spanning-pv0.img', PE_START + 16 * EXTENT),
                 Image('spanning-pv1.img', PE_START + 16 * EXTENT)],
                'two physical volumes: a linear volume spanning both, and one volume on each'),
        Fixture('striped', 'tsk_striped',
                [PV('pv0', 'striped-pv0.img', 20), PV('pv1', 'striped-pv1.img', 20)],
                [LV('stripe64k', [Seg(0, 16, [('pv0', 0), ('pv1', 0)], 64 * KIB)], Ext4()),
                 LV('stripe4k', [Seg(0, 8, [('pv0', 8), ('pv1', 8)], 4 * KIB)], Ext4()),
                 # The first stripe on the second physical volume.
                 LV('mixed', [Seg(0, 4, [('pv0', 12)]),
                              Seg(4, 8, [('pv1', 12), ('pv0', 16)], 128 * KIB),
                              Seg(12, 4, [('pv1', 16)])], Ext4())],
                [Image('striped-pv0.img', PE_START + 20 * EXTENT),
                 Image('striped-pv1.img', PE_START + 20 * EXTENT)],
                'two stripes over two physical volumes: 64 KiB (the default), '
                '4 KiB (the smallest), and a volume whose linear segments enclose '
                'a striped one of 128 KiB whose first stripe is on pv1'),
        Fixture('hidden', 'tsk_hidden',
                [PV('pv0', 'hidden.img', 24)],
                [LV('data', [Seg(0, 8, [('pv0', 0)])], Ext4())] +
                thin_pool_lvs(pool_pe=10, data_extents=12, meta_pe=9, spare_pe=8,
                              virtual_extents=32),
                [Image('hidden.img', PE_START + 24 * EXTENT)],
                'hidden volumes (thin pool data and metadata, pool metadata spare) and '
                'unsupported ones (thin pool, thin volume) next to a linear volume'),
        Fixture('partition', 'tsk_partition',
                [PV('pv0', 'partition.img', 8, offset=gpt_start)],
                [LV('inpart', [Seg(0, 8, [('pv0', 0)])], Ext4())],
                [Image('partition.img', gpt_start + PE_START + 8 * EXTENT + MIB,
                       partition=(gpt_start, PE_START + 8 * EXTENT))],
                'a physical volume in a GPT partition at 2 MiB (a non-zero pool offset)'),
        Fixture('nomda', 'tsk_nomda',
                [PV('pv0', 'nomda-pv0.img', 8), PV('pv1', 'nomda-pv1.img', 8, mda=False)],
                [LV('onpv0', [Seg(0, 8, [('pv0', 0)])], Ext4()),
                 LV('onpv1', [Seg(0, 8, [('pv1', 0)])], Ext4())],
                [Image('nomda-pv0.img', PE_START + 8 * EXTENT),
                 Image('nomda-pv1.img', PE_START + 8 * EXTENT)],
                'a member without a metadata area (pvcreate --metadatacopies 0) next to '
                'one with'),
        Fixture('wrapped', 'tsk_wrapped',
                [PV('pv0', 'wrapped.img', 8)],
                [LV('data', [Seg(0, 8, [('pv0', 0)])], Ext4())],
                [Image('wrapped.img', PE_START + 8 * EXTENT)],
                'the metadata text wraps around the end of the metadata area: its first '
                '512 bytes are the last sector of the area, the rest follows the header',
                mda='wrap'),
        Fixture('stale', 'tsk_stale',
                [PV('pv0', 'stale.img', 16)],
                [LV('first', [Seg(0, 8, [('pv0', 0)])], Ext4()),
                 LV('second', [Seg(0, 8, [('pv0', 8)])], Ext4())],
                [Image('stale.img', PE_START + 16 * EXTENT)],
                'an older copy of the metadata (seqno 1, only the volume first) is left in '
                'the metadata area before the current one (seqno 2)',
                mda='stale'),
    ]


FIXTURES = fixtures()
FIXTURE_BY_NAME = {f.name: f for f in FIXTURES}


# --- LVM on-disk structures ----------------------------------------------

def metadata_text(fx, seqno=1, lvs=None):
    """The volume group's text metadata as lvm2 writes it on disk
    (text_vg_export_raw: no indentation, no comments but those inside a
    format string, the VG section first and the header fields after it;
    checked against what AlmaLinux 9.9's lvm2 2.03.33 wrote on the
    Validation VM). `lvs`: the logical volumes, if not all of fx's (the
    older copy of the fixture 'stale')."""
    lvs = fx.lvs if lvs is None else lvs
    o = []
    o.append('%s {' % fx.vg)
    o.append('id = "%s"' % dashed(lvm_id(fx.name, 'vg')))
    o.append('seqno = %d' % seqno)
    o.append('format = "lvm2"')
    o.append('status = ["RESIZEABLE", "READ", "WRITE"]')
    o.append('flags = []')
    o.append('extent_size = %d' % (EXTENT // SECTOR))
    o.append('max_lv = 0')
    o.append('max_pv = 0')
    o.append('metadata_copies = 0')
    o.append('')
    o.append('physical_volumes {')
    for i, pv in enumerate(fx.pvs):
        assert pv.name == 'pv%d' % i
        o.append('')
        o.append('%s {' % pv.name)
        o.append('id = "%s"' % dashed(lvm_id(fx.name, pv.name)))
        o.append('device = "/dev/loop%d"' % i)
        o.append('')
        o.append('status = ["ALLOCATABLE"]')
        o.append('flags = []')
        o.append('dev_size = %d' % (pv.size // SECTOR))
        o.append('pe_start = %d' % (PE_START // SECTOR))
        o.append('pe_count = %d' % pv.pe_count)
        o.append('}')
    o.append('}')
    o.append('')
    o.append('logical_volumes {')
    for lv in lvs:
        o.append('')
        o.append('%s {' % lv.name)
        o.append('id = "%s"' % dashed(lvm_id(fx.name, 'lv', lv.name)))
        o.append('status = ["READ", "WRITE"%s]' % (', "VISIBLE"' if lv.visible else ''))
        o.append('flags = []')
        o.append('creation_time = %d' % CREATION_TIME)
        o.append('creation_host = "%s"' % CREATION_HOST)
        segs = lv.segs if lv.kind == 'striped' else [Seg(0, lv.extents, [])]
        o.append('segment_count = %d' % len(segs))
        for n, s in enumerate(segs, 1):
            o.append('')
            o.append('segment%d {' % n)
            o.append('start_extent = %d' % s.start)
            o.append('extent_count = %d' % s.count)
            o.append('')
            o.append('type = "%s"' % lv.kind)
            if lv.kind == 'striped':
                o.append('stripe_count = %d' % len(s.areas))
                if len(s.areas) > 1:
                    o.append('stripe_size = %d' % (s.stripe_size // SECTOR))
                o.append('')
                o.append('stripes = [')
                for k, (pv, pe) in enumerate(s.areas):
                    o.append('"%s", %d%s' % (pv, pe, '' if k == len(s.areas) - 1 else ','))
                o.append(']')
            else:
                o.extend(lv.extra)
            o.append('}')
        o.append('}')
    o.append('}')
    o.append('')
    o.append('}')
    o.append('# Generated by LVM2 version 2.03.32(2) (2025-05-05): Tue Nov 14 22:13:20 2023')
    o.append('')
    o.append('contents = "Text Format Volume Group"')
    o.append('version = 1')
    o.append('')
    o.append('description = ""')
    o.append('')
    o.append('creation_host = "%s"\t# Linux %s' % (CREATION_HOST, CREATION_HOST))
    # ctime() ends in a newline of its own, so the text ends in a blank line.
    o.append('creation_time = %d\t# Tue Nov 14 22:13:20 2023\n' % CREATION_TIME)
    return ('\n'.join(o) + '\n').encode()


def label_sector(fx, pv):
    """Sector 1 of the PV: label_header and pv_header (lvm2
    lib/label/label.h, lib/format_text/layout.h)."""
    body = bytearray()
    body += lvm_id(fx.name, pv.name).encode()          # pv_uuid
    body += struct.pack('<Q', pv.size)                  # device_size_xl
    body += struct.pack('<QQ', PE_START, 0)             # data area: to the end
    body += struct.pack('<QQ', 0, 0)
    if pv.mda:
        body += struct.pack('<QQ', MDA_START, MDA_SIZE)  # metadata area
    body += struct.pack('<QQ', 0, 0)
    body += struct.pack('<II', 2, 1)                    # extension: version 2, PV_EXT_USED
    body += struct.pack('<QQ', 0, 0)                    # no bootloader areas
    sector = bytearray(SECTOR)
    sector[0:8] = b'LABELONE'
    struct.pack_into('<Q', sector, 8, 1)                # sector_xl
    struct.pack_into('<I', sector, 20, 32)              # offset_xl
    sector[24:32] = b'LVM2 001'
    sector[32:32 + len(body)] = body
    struct.pack_into('<I', sector, 16, lvm_crc(bytes(sector[20:])))
    return bytes(sector)


def mda_header(text, offset=MDA_TEXT_OFFSET):
    """The metadata area header for text (which ends in its NUL) at
    `offset` in the area."""
    h = bytearray(SECTOR)
    h[4:20] = FMTT_MAGIC
    struct.pack_into('<IQQ', h, 20, 1, MDA_START, MDA_SIZE)
    struct.pack_into('<QQII', h, 40, offset, len(text), lvm_crc(text), 0)
    struct.pack_into('<I', h, 0, lvm_crc(bytes(h[4:])))
    return bytes(h)


def mda_area(fx):
    """The metadata area of fx's physical volumes: its header, and the
    pieces written after it as (offset in the area, bytes). lvm2 writes a
    new copy of the text at the next 512-byte boundary after the current
    one, and goes on after the header when it reaches the end of the area
    (lib/format_text/format-text.c, _vg_write_raw); the header's one raw
    location names the current copy."""
    seqno = 2 if fx.mda == 'stale' else 1
    text = metadata_text(fx, seqno) + b'\0'
    if fx.mda == 'wrap':
        offset = MDA_SIZE - SECTOR
        pieces = [(offset, text[:SECTOR]), (MDA_TEXT_OFFSET, text[SECTOR:])]
        if len(text) <= SECTOR:
            raise Fail('%s: the metadata is too short to wrap' % fx.name)
    elif fx.mda == 'stale':
        old = metadata_text(fx, 1, fx.lvs[:1]) + b'\0'
        offset = MDA_TEXT_OFFSET + -(-len(old) // SECTOR) * SECTOR
        pieces = [(MDA_TEXT_OFFSET, old), (offset, text)]
    else:
        offset = MDA_TEXT_OFFSET
        pieces = [(offset, text)]
    if any(off + len(data) > MDA_SIZE for off, data in pieces):
        raise Fail('%s: metadata too large' % fx.name)
    return mda_header(text, offset), pieces


def extent_map(fx, lv, shift=0):
    """(volume byte offset, image name, image byte offset, length) of every
    piece of the volume. `shift` moves the first segment that many extents
    further on disk (the one-extent-off break)."""
    out = []
    for n, s in enumerate(lv.segs):
        base = s.start * EXTENT
        moved = shift if n == 0 else 0
        stripes = len(s.areas)
        if stripes == 1:
            pv, pe = s.areas[0]
            p = fx.pv(pv)
            out.append((base, p.image, p.offset + PE_START + (pe + moved) * EXTENT, s.count * EXTENT))
            continue
        if s.count % stripes:
            raise Fail('%s/%s: %d extents do not divide into %d stripes' % (fx.name, lv.name, s.count, stripes))
        chunk = s.stripe_size
        per_stripe = s.count // stripes * EXTENT
        for k in range(s.count * EXTENT // chunk):
            pv, pe = s.areas[k % stripes]
            p = fx.pv(pv)
            off = (k // stripes) * chunk
            assert off < per_stripe
            out.append((base + k * chunk, p.image,
                        p.offset + PE_START + (pe + moved) * EXTENT + off, chunk))
    return out


def check_layout(fx):
    """No two pieces overlap, every piece is inside its PV, and the PVs fit
    their images."""
    used = {}
    for lv in fx.lvs:
        for s in lv.segs:
            per = s.count // len(s.areas)
            for pv, pe in s.areas:
                p = fx.pv(pv)
                if pe + per > p.pe_count:
                    raise Fail('%s/%s: extents %d-%d past the end of %s' % (fx.name, lv.name, pe, pe + per - 1, pv))
                for e in range(pe, pe + per):
                    if (pv, e) in used:
                        raise Fail('%s: %s extent %d used by %s and %s' % (fx.name, pv, e, used[(pv, e)], lv.name))
                    used[(pv, e)] = lv.name
    for p in fx.pvs:
        img = next(i for i in fx.images if i.name == p.image)
        if p.offset + p.size > img.size:
            raise Fail('%s: %s does not fit %s' % (fx.name, p.name, img.name))


# --- Tools ------------------------------------------------------------------

def run(args, what, env=None, **kw):
    e = dict(os.environ, LC_ALL='C', TZ='UTC')
    if env:
        e.update(env)
    r = subprocess.run(args, stdout=subprocess.PIPE, stderr=subprocess.PIPE, env=e, **kw)
    if r.returncode != 0:
        raise Fail('%s failed (exit %d): %s' % (what, r.returncode,
                   (r.stderr or r.stdout).decode(errors='replace').strip()[-2000:]))
    return r.stdout.decode(errors='replace')


def ensure_tools():
    missing = [t for t in ('mkfs.ext4', 'debugfs', 'sfdisk', 'xz') if not shutil.which(t)]
    if missing:
        raise Fail('missing %s: run this in the devcontainer (.devcontainer/Dockerfile)' % ', '.join(missing))
    run(['make', '-s', '-C', REPO, '-f', MANIFEST_MK, 'build/vm-tools/tsk-harness',
         'build/vm-tools/compare-manifests'], 'building tsk-harness and compare-manifests')


def sha256_file(path):
    h = hashlib.sha256()
    with open(path, 'rb') as f:
        while True:
            b = f.read(4 * MIB)
            if not b:
                return h.hexdigest()
            h.update(b)


def copy_sparse(src, dst, dst_off, length, src_off=0):
    """Copies length bytes of file src at src_off to dst at dst_off, leaving
    blocks of zeros as holes (the destination was made with truncate)."""
    with open(src, 'rb') as s, open(dst, 'r+b') as d:
        s.seek(src_off)
        done = 0
        while done < length:
            b = s.read(min(64 * KIB, length - done))
            if not b:
                raise Fail('%s ends before %d bytes' % (src, length))
            if b.count(0) != len(b):
                d.seek(dst_off + done)
                d.write(b)
            done += len(b)


# --- Volume content -----------------------------------------------------------

def ext4_tree(fx, lv):
    """The tree of an ext4 volume: (path, type, mode, uid, gid, data or
    target). Every field the comparison step compares is fixed."""
    note = ('LVM fixture %s, volume %s\n' % (fx.name, lv.name)).encode()
    big = stamped('%s/%s/big.bin' % (fx.name, lv.name), int(lv.size * lv.content.big_fraction) // 4096 * 4096)
    return [
        ('/', 'dir', 0o755, 0, 0, None),
        ('/lost+found', 'dir', 0o700, 0, 0, None),
        ('/dir', 'dir', 0o750, 1000, 100, None),
        ('/dir/note.txt', 'file', 0o640, 1001, 100, note),
        ('/big.bin', 'file', 0o644, 0, 0, big),
        ('/empty', 'file', 0o600, 0, 0, b''),
        ('/link', 'symlink', 0o777, 0, 0, b'dir/note.txt'),
    ]


def entry_times(i):
    """atime, mtime, ctime, crtime of the i-th entry: whole seconds in 2001
    to 2033, distinct for every field."""
    base = 1000000000 + i * 1000003
    return base + 1, base + 2, base + 3, base + 4


def encode_path(raw):
    out = []
    for c in raw:
        if 0x21 <= c <= 0x7e and c != 0x25:
            out.append(chr(c))
        else:
            out.append('%%%02X' % c)
    s = ''.join(out)
    return '%2D' if s == '-' else s


def build_ext4(fx, lv, tmpdir):
    """Builds the ext4 volume and its expected Manifest. Returns (image,
    Manifest text)."""
    tree = ext4_tree(fx, lv)
    image = os.path.join(tmpdir, '%s-%s.ext4' % (fx.name, lv.name))
    stage = os.path.join(tmpdir, 'stage-%s-%s' % (fx.name, lv.name))
    os.makedirs(stage)
    env = {'E2FSPROGS_FAKE_TIME': FAKE_TIME}
    run(['mkfs.ext4', '-q', '-F', '-b', '4096', '-I', '256', '-O', '^has_journal',
         '-U', uuid_of(fx.name, lv.name, 'ext4'),
         '-E', 'hash_seed=%s,root_owner=0:0' % uuid_of(fx.name, lv.name, 'hash'),
         '-L', lv.name[:16], image, str(lv.size // KIB) + 'k'], 'mkfs.ext4', env=env)
    cmds = []
    for i, (path, typ, mode, uid, gid, data) in enumerate(tree):
        name = path.lstrip('/')
        if path in ('/', '/lost+found'):
            pass
        elif typ == 'dir':
            cmds.append('mkdir %s' % name)
        elif typ == 'file':
            src = os.path.join(stage, '%d' % i)
            with open(src, 'wb') as f:
                f.write(data)
            cmds.append('write %s %s' % (src, name))
        elif typ == 'symlink':
            cmds.append('symlink %s %s' % (name, data.decode()))
        spec = '<2>' if path == '/' else name
        fmt = {'dir': 0o040000, 'file': 0o100000, 'symlink': 0o120000}[typ]
        cmds.append('sif %s mode 0%o' % (spec, fmt | mode))
        cmds.append('sif %s uid %d' % (spec, uid))
        cmds.append('sif %s gid %d' % (spec, gid))
        for field, t in zip(('atime', 'mtime', 'ctime', 'crtime'), entry_times(i)):
            cmds.append('sif %s %s @%d' % (spec, field, t))
    script = os.path.join(stage, 'debugfs.cmds')
    with open(script, 'w') as f:
        f.write('\n'.join(cmds) + '\n')
    r = subprocess.run(['debugfs', '-w', '-f', script, image], stdout=subprocess.PIPE,
                       stderr=subprocess.PIPE, env=dict(os.environ, LC_ALL='C', **env))
    errors = [line for line in r.stderr.decode(errors='replace').splitlines()
              if not re.match(r'^debugfs [0-9]', line)]
    if r.returncode != 0 or errors:
        raise Fail('debugfs on %s/%s: %s' % (fx.name, lv.name, '; '.join(errors)))
    # Inode numbers, link counts and directory sizes are mkfs.ext4's and
    # debugfs's choices: read them back.
    lines = ['#tsk-manifest v1',
             '# Expected Manifest of the ext4 volume %s of the LVM Fixture image %s.' % (lv.name, fx.name),
             '# Written by %s from its tree description; inode numbers, link counts' % SELF,
             '# and directory sizes read back with debugfs.']
    for i, (path, typ, mode, uid, gid, data) in enumerate(tree):
        spec = '<2>' if path == '/' else path.lstrip('/')
        st = run(['debugfs', '-R', 'stat %s' % spec, image], 'debugfs stat %s' % path)
        ino = int(re.search(r'Inode: (\d+)', st).group(1))
        links = int(re.search(r'Links: (\d+)', st).group(1))
        size = int(re.search(r'Size: (\d+)', st).group(1))
        atime, mtime, ctime, crtime = entry_times(i)
        target = encode_path(data) if typ == 'symlink' else '-'
        sha = hashlib.sha256(data).hexdigest() if typ == 'file' else '-'
        if typ == 'file' and size != len(data):
            raise Fail('%s/%s %s: size %d, not %d' % (fx.name, lv.name, path, size, len(data)))
        lines.append('\t'.join([encode_path(path.encode()), typ, str(ino), '%04o' % mode, str(uid),
                                str(gid), str(size), str(links), target, sha,
                                '%d000000000' % mtime, '%d000000000' % ctime,
                                '%d000000000' % crtime, '%d000000000' % atime]))
    return image, '\n'.join(lines) + '\n'


def check_ext4(fx, lv, image, manifest, tmpdir):
    """The harness's walk of the bare ext4 volume (libtsk's ext4, the
    Control) must equal the expected Manifest under the Strict rules."""
    mpath = os.path.join(tmpdir, '%s-%s.expected' % (fx.name, lv.name))
    with open(mpath, 'w') as f:
        f.write(manifest)
    walked = os.path.join(tmpdir, '%s-%s.walked' % (fx.name, lv.name))
    run([HARNESS, '-o', walked, image], 'tsk-harness on %s/%s' % (fx.name, lv.name))
    run([COMPARE, '--ground-truth', mpath, '--run', walked, '--mode', 'strict'],
        'compare-manifests %s/%s' % (fx.name, lv.name))


def volume_content(fx, lv, tmpdir, log):
    """(content file, Manifest text or None, Manifest reference or None) of
    a volume; the content file is exactly the volume's size."""
    c = lv.content
    if isinstance(c, Ext4):
        image, manifest = build_ext4(fx, lv, tmpdir)
        check_ext4(fx, lv, image, manifest, tmpdir)
        log.append('%s: ext4, %d MiB, Manifest checked with tsk-harness' % (lv.name, lv.size // MIB))
        return image, manifest, None
    if isinstance(c, XfsFixture):
        image = os.path.join(tmpdir, 'xfs-%s.img' % c.variant)
        if not os.path.exists(image):
            with open(image, 'wb') as f:
                run_to(['xz', '-d', '-c', os.path.join(XFS_FIXTURES, c.variant + '.img.xz')], f)
        if os.path.getsize(image) != lv.size:
            raise Fail('%s/%s: the XFS Fixture image %s is %d bytes, the volume %d'
                       % (fx.name, lv.name, c.variant, os.path.getsize(image), lv.size))
        log.append('%s: the XFS Fixture image %s' % (lv.name, c.variant))
        return image, None, '../xfs/%s.manifest' % c.variant
    return None, None, None


def run_to(args, f):
    r = subprocess.run(args, stdout=f, stderr=subprocess.PIPE)
    if r.returncode != 0:
        raise Fail('%s failed: %s' % (' '.join(args), r.stderr.decode(errors='replace')))


# --- Building -------------------------------------------------------------

def zeros_sha256(n):
    h = hashlib.sha256()
    z = bytes(MIB)
    while n > 0:
        h.update(z[:min(n, MIB)])
        n -= MIB
    return h.hexdigest()


def build_fixture(fx, outdir, tmpdir, breaks=None):
    """Writes fx's images, record and Manifests (uncompressed) to outdir.
    Returns the report lines."""
    check_layout(fx)
    log = []
    for img in fx.images:
        path = os.path.join(outdir, img.name)
        with open(path, 'wb') as f:
            f.truncate(img.size)
        if img.partition:
            start, size = img.partition
            script = ('label: gpt\nlabel-id: %s\nfirst-lba: 34\n'
                      'start=%d, size=%d, type=E6D6D379-F507-44C2-A23C-238F2A3DF928, uuid=%s, name="lvm"\n'
                      % (uuid_of(fx.name, img.name, 'disk'), start // SECTOR, size // SECTOR,
                         uuid_of(fx.name, img.name, 'part')))
            run(['sfdisk', '--no-reread', '--no-tell-kernel', '-q', path], 'sfdisk', input=script.encode())
    header, pieces = mda_area(fx)
    for pv in fx.pvs:
        path = os.path.join(outdir, pv.image)
        with open(path, 'r+b') as f:
            f.seek(pv.offset + SECTOR)
            f.write(label_sector(fx, pv))
            if pv.mda:
                f.seek(pv.offset + MDA_START)
                f.write(header)
                for off, data in pieces:
                    f.seek(pv.offset + MDA_START + off)
                    f.write(data)
    rec = [RECORD_HEADER,
           '# LVM Fixture image %s: %s.' % (fx.name, fx.note),
           '# Written by %s; rebuild it rather than editing. Format: test/vm/README.md,' % SELF,
           '# "LVM fixture images".',
           '\t'.join(['vg', fx.vg, dashed(lvm_id(fx.name, 'vg')), str(EXTENT // SECTOR),
                      str(sum(p.pe_count for p in fx.pvs))])]
    for pv in fx.pvs:
        rec.append('\t'.join(['pv', pv.name, pv.image, str(pv.offset), str(pv.size),
                              dashed(lvm_id(fx.name, pv.name)), str(pv.pe_count),
                              'mda' if pv.mda else 'no-mda']))
    broken = False
    manifests = {}
    for index, lv in enumerate(fx.lvs):
        content, manifest, ref = volume_content(fx, lv, tmpdir, log)
        shift = 0
        if breaks == 'one-extent-off' and content and not broken and manifest is not None:
            # One extent further on, or back if that would leave the
            # physical volume: the image keeps its size.
            first = lv.segs[0]
            per = first.count // len(first.areas)
            fits = all(pe + 1 + per <= fx.pv(pv).pe_count for pv, pe in first.areas)
            shift, broken = (1 if fits else -1), True
            log.append('%s: BROKEN on purpose: first segment placed one extent %s'
                       % (lv.name, 'further on' if fits else 'back'))
        if content:
            for vol_off, image, img_off, length in extent_map(fx, lv, shift):
                copy_sparse(content, os.path.join(outdir, image), img_off, length, vol_off)
            sha = sha256_file(content)
        elif lv.openable:
            sha = zeros_sha256(lv.size)
        else:
            sha = '-'
        mref = '-'
        if manifest is not None:
            mref = '%s-%s.manifest' % (fx.name, lv.name)
            manifests[mref] = manifest
        elif ref:
            mref = ref
        segs = ','.join('%d+%d:%s' % (s.start, s.count, '/'.join('%s@%d' % a for a in s.areas) +
                                       ('~%d' % s.stripe_size if s.stripe_size else ''))
                        for s in lv.segs) or '-'
        rec.append('\t'.join(['lv', str(index), lv.name, str(lv.size), lv.type_name,
                              'visible' if lv.visible else 'hidden',
                              'openable' if lv.openable else 'not-openable', sha, mref, segs]))
    if breaks and not broken:
        raise Fail('%s: nothing to break' % fx.name)
    for img in fx.images:
        rec.append('\t'.join(['image', img.name, str(img.size),
                              sha256_file(os.path.join(outdir, img.name))]))
    with open(os.path.join(outdir, fx.name + '.volumes'), 'w') as f:
        f.write('\n'.join(rec) + '\n')
    for name, text_ in manifests.items():
        with open(os.path.join(outdir, name), 'w') as f:
            f.write(text_)
    return log


def outputs(fx):
    """The committed files of fx: (file name, compressed?)."""
    out = [(img.name, True) for img in fx.images]
    out.append((fx.name + '.volumes', False))
    out += [('%s-%s.manifest' % (fx.name, lv.name), True) for lv in fx.lvs if isinstance(lv.content, Ext4)]
    return out


def compress(src, dst):
    """xz -9 single-threaded: the output depends only on the input."""
    with open(dst, 'wb') as f:
        run_to(['xz', '-9', '-T1', '-c', src], f)


def rel(path):
    return os.path.relpath(path, REPO)


def print_report(name, lines):
    print('== %s' % name)
    for line in lines:
        print('   ' + line)
    sys.stdout.flush()


def cmd_build(fxs, out, breaks):
    final = out or HERE
    os.makedirs(final, exist_ok=True)
    with tempfile.TemporaryDirectory(prefix='lvm-fixture-') as tmp:
        staged = os.path.join(tmp, 'out')
        os.makedirs(staged)
        reports = []
        for fx in fxs:
            work = os.path.join(tmp, 'work-' + fx.name)
            os.makedirs(work)
            reports.append((fx, build_fixture(fx, staged, work, breaks)))
            shutil.rmtree(work)
        for fx, report in reports:
            written = []
            for name, packed in outputs(fx):
                src = os.path.join(staged, name)
                if packed:
                    dst = os.path.join(final, name + '.xz')
                    compress(src, dst)
                else:
                    dst = os.path.join(final, name)
                    shutil.copyfile(src, dst)
                written.append('%s (%d bytes)' % (os.path.relpath(dst, REPO) if final == HERE else dst,
                                                  os.path.getsize(dst)))
            print_report(fx.name, report + ['wrote ' + ', '.join(written)])


def cmd_verify(fxs):
    """Rebuilds each fixture and compares every output, decompressed, with
    the committed one, byte for byte."""
    bad = []
    with tempfile.TemporaryDirectory(prefix='lvm-fixture-') as tmp:
        for fx in fxs:
            out = os.path.join(tmp, 'out-' + fx.name)
            work = os.path.join(tmp, 'work-' + fx.name)
            os.makedirs(out)
            os.makedirs(work)
            report = build_fixture(fx, out, work)
            for name, packed in outputs(fx):
                committed = os.path.join(HERE, name + ('.xz' if packed else ''))
                if not os.path.exists(committed):
                    report.append('FAIL %s: not committed' % rel(committed))
                    bad.append(name)
                    continue
                if packed:
                    plain = os.path.join(work, name + '.committed')
                    with open(plain, 'wb') as f:
                        run_to(['xz', '-d', '-c', committed], f)
                else:
                    plain = committed
                a, b = sha256_file(plain), sha256_file(os.path.join(out, name))
                if a == b:
                    report.append('identical: %s (sha256 %s)' % (rel(committed), a[:16]))
                else:
                    report.append('FAIL %s differs from the rebuild' % rel(committed))
                    bad.append(name)
            shutil.rmtree(out)
            shutil.rmtree(work)
            print_report(fx.name, report)
    if bad:
        raise Fail('not byte-identical to the rebuild: %s' % ', '.join(bad))


# --- The VM cross-check --------------------------------------------------------

def record_segment_types(lv_type, segments):
    """The segment types lvs reports for a volume of the record, in order:
    for a linear or striped volume one per segment of its segments field
    (start+count:areas[~stripe-size], comma-separated), linear for one area
    and striped for several; for any other type, that type once."""
    if lv_type not in ('linear', 'striped'):
        return [lv_type]
    types = []
    for seg in segments.split(','):
        areas = seg.split(':', 1)[1].split('~', 1)[0]
        types.append('striped' if '/' in areas else 'linear')
    return types


def read_record(path):
    rec = {'vg': None, 'pvs': [], 'lvs': [], 'images': []}
    with open(path) as f:
        lines = f.read().splitlines()
    if not lines or lines[0] != RECORD_HEADER:
        raise Fail('%s: not a fixture record' % path)
    for line in lines[1:]:
        if not line or line.startswith('#'):
            continue
        f = line.split('\t')
        if f[0] == 'vg':
            rec['vg'] = f[1]
        elif f[0] == 'pv':
            rec['pvs'].append(f)
        elif f[0] == 'lv':
            rec['lvs'].append({'name': f[2], 'size': int(f[3]), 'type': f[4], 'visible': f[5] == 'visible',
                               'openable': f[6] == 'openable', 'sha256': f[7],
                               'seg_types': record_segment_types(f[4], f[9])})
        elif f[0] == 'image':
            rec['images'].append(f)
    return rec


def cmd_vm_compare(name, results, record=None):
    """Compares the guest's results for one fixture (tsk-validate.sh
    lvm-fixture) with the record. Prints one line per finding; returns the
    number of failures."""
    rec = read_record(record or os.path.join(HERE, name + '.volumes'))
    seen, hashes, errors = {}, {}, []
    with open(results) as f:
        for line in f.read().splitlines():
            p = line.split('\t')
            if p[0] == 'lvs' and len(p) == 4:
                # lvs puts a hidden volume's name in brackets, and lists a
                # volume once per segment, in the volume's order.
                hidden = p[1].startswith('[') and p[1].endswith(']')
                lv = seen.setdefault(p[1].strip('[]'), (int(p[2]), [], hidden))
                lv[1].append(p[3])
            elif p[0] == 'sha256' and len(p) == 3:
                hashes[p[1]] = p[2]
            elif p[0] == 'error':
                errors.append('\t'.join(p[1:]))
    fails = 0

    def fail(msg):
        nonlocal fails
        fails += 1
        print('FAIL %s: %s' % (name, msg))

    for e in errors:
        fail('guest: %s' % e)
    for lv in rec['lvs']:
        got = seen.pop(lv['name'], None)
        if got is None:
            fail('%s: not listed by lvs' % lv['name'])
            continue
        if got[0] != lv['size']:
            fail('%s: size %d in the record, %d by lvs' % (lv['name'], lv['size'], got[0]))
        if got[1] != lv['seg_types']:
            fail('%s: segment types %s in the record, %s by lvs'
                 % (lv['name'], ','.join(lv['seg_types']), ','.join(got[1])))
        if got[2] == lv['visible']:
            fail('%s: %s in the record, %s by lvs' % (lv['name'], 'visible' if lv['visible'] else 'hidden',
                                                     'hidden' if got[2] else 'visible'))
        if lv['visible'] and lv['openable']:
            h = hashes.get(lv['name'])
            if h is None:
                fail('%s: not activated and hashed' % lv['name'])
            elif h != lv['sha256']:
                fail('%s: content sha256 %s in the record, %s on the activated volume'
                     % (lv['name'], lv['sha256'], h))
            else:
                print('OK   %s: %s, %d bytes, content sha256 matches' % (name, lv['name'], lv['size']))
        else:
            print('OK   %s: %s, %d bytes (%s, %s; listed, not activated)'
                  % (name, lv['name'], lv['size'], 'visible' if lv['visible'] else 'hidden',
                     'openable' if lv['openable'] else 'not openable'))
    for extra in sorted(seen):
        fail('%s: listed by lvs, not in the record' % extra)
    return fails


def main(argv):
    ap = argparse.ArgumentParser(description='Build and check the LVM Fixture images.')
    ap.add_argument('command', choices=['build', 'verify', 'vm-compare'])
    ap.add_argument('args', nargs='*', metavar='FIXTURE',
                    help='default: all (%s); vm-compare: FIXTURE RESULTS' % ', '.join(f.name for f in FIXTURES))
    ap.add_argument('--out', metavar='DIR', help='build: write here instead of %s' % rel(HERE))
    ap.add_argument('--break', dest='breaks', choices=['one-extent-off'],
                    help='build: write a deliberately wrong fixture (needs --out)')
    ap.add_argument('--record', metavar='FILE', help='vm-compare: the record (default: the committed one)')
    a = ap.parse_args(argv)
    try:
        if a.command == 'vm-compare':
            if len(a.args) != 2:
                raise Fail('vm-compare needs FIXTURE RESULTS')
            return 1 if cmd_vm_compare(a.args[0], a.args[1], a.record) else 0
        unknown = [n for n in a.args if n not in FIXTURE_BY_NAME]
        if unknown:
            raise Fail('unknown fixture %s' % ', '.join(unknown))
        if a.breaks and not a.out:
            raise Fail('--break needs --out: a broken fixture is never committed')
        fxs = [FIXTURE_BY_NAME[n] for n in a.args] if a.args else FIXTURES
        ensure_tools()
        if a.command == 'build':
            cmd_build(fxs, a.out, a.breaks)
        else:
            cmd_verify(fxs)
    except Fail as e:
        print('FAIL: %s' % e, file=sys.stderr)
        return 1
    print('PASS: %s %s' % (a.command, ' '.join(f.name for f in fxs)))
    return 0


if __name__ == '__main__':
    sys.exit(main(sys.argv[1:]))
