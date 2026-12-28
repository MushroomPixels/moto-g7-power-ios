#!/usr/bin/env python3
"""Build, list and extract the ocean dev payload: a small HFSX (case-sensitive
HFS+) volume that tools/mkboot-xnu.sh carries in the boot image as xnu's RAM
disk (/dev/md0), mounted read-only on the phone by ocean-devload at
/private/var/ocean/dev (docs/dev-payload.md).

    ocean-devpayload.py build OUT.img STAGING_DIR [--name NAME] [--size BYTES]
    ocean-devpayload.py ls IMG
    ocean-devpayload.py extract IMG DESTDIR

build: every file, directory and symlink under STAGING_DIR goes into the
volume, owned by root:wheel, with the mode bits of the source (directories
0755). Written from scratch in user space (no mount, no sudo): volume header
and alternate header, allocation bitmap, an empty extents and attributes
B-tree and the catalog B-tree, every file in one contiguous extent. The
image size is a multiple of 16 KB (mkpayload.py pads the RAM disk to that,
so the volume ends exactly where /dev/md0 ends). Check it with
fsck.hfsplus -n OUT.img.

ls / extract read such an image back (only what build writes: no extents
overflow, no hard links, no resource forks) and are used to check it.

SPDX-License-Identifier: MIT
"""
import os
import stat
import struct
import sys
import time

BLOCK = 4096
CAT_NODE = 4096
EXT_NODE = 4096
ATTR_NODE = 8192
HFS_EPOCH = 2082844800          # 1904-01-01 -> 1970-01-01
FIRST_CNID = 16                 # kHFSFirstUserCatalogNodeID
ROOT_PARENT, ROOT_CNID = 1, 2
FOLDER, FILE, FOLDER_THREAD, FILE_THREAD = 1, 2, 3, 4
THREAD_EXISTS, HAS_FOLDER_COUNT = 0x0002, 0x0010
ALIGN = 16384                   # mkpayload.py rounds the RAM disk to 16 KB


def u16name(name):
    return name.encode('utf-16-be')


def cat_key(parent, name):
    n = u16name(name)
    return struct.pack('>HIH', 6 + len(n), parent, len(n) // 2) + n


def sort_key(parent, name):
    """HFSX binary order: parent CNID, then the UTF-16 code units."""
    n = u16name(name)
    return (parent, [int.from_bytes(n[i:i + 2], 'big') for i in range(0, len(n), 2)])


def perms(mode):
    # ownerID, groupID, adminFlags, ownerFlags, fileMode, special
    return struct.pack('>IIBBHI', 0, 0, 0, 0, mode, 1 if not stat.S_ISDIR(mode) else 0)


def fork(size, start, nblocks, clump=0):
    ext = struct.pack('>II', start, nblocks) if nblocks else b''
    return struct.pack('>QII', size, clump, nblocks) + ext.ljust(64, b'\0')


class Node:
    def __init__(self, name, path, mode, parent=None):
        self.name, self.path, self.mode, self.parent = name, path, mode, parent
        self.children = []
        self.cnid = None
        self.data = b''
        self.start = 0


def check_name(name):
    if not name or len(name) > 255 or '/' in name or ':' in name or not name.isascii() \
            or not name.isprintable():
        sys.exit(f'ocean-devpayload: unsupported file name {name!r} (printable ASCII, no ":")')


def scan(staging):
    root = Node('', staging, 0o040755)
    todo = [root]
    while todo:
        d = todo.pop()
        for name in sorted(os.listdir(d.path)):
            check_name(name)
            p = os.path.join(d.path, name)
            st = os.lstat(p)
            if stat.S_ISLNK(st.st_mode):
                n = Node(name, p, stat.S_IFLNK | 0o755, d)
                n.data = os.readlink(p).encode()
            elif stat.S_ISDIR(st.st_mode):
                n = Node(name, p, stat.S_IFDIR | 0o755, d)
                todo.append(n)
            elif stat.S_ISREG(st.st_mode):
                n = Node(name, p, stat.S_IFREG | (st.st_mode & 0o7777), d)
                n.data = open(p, 'rb').read()
            else:
                sys.exit(f'ocean-devpayload: {p}: not a file, directory or symlink')
            d.children.append(n)
    return root


def walk(node):
    yield node
    for c in node.children:
        yield from walk(c)


def btree_header_node(node_size, total_nodes, used_nodes, depth, root, leaf_records, first_leaf,
                      last_leaf, max_key, btype_cmp, attributes):
    """Node 0 of a B-tree: header record, 128-byte user record, map record."""
    out = bytearray(node_size)
    struct.pack_into('>IIbBHH', out, 0, 0, 0, 1, 0, 3, 0)
    struct.pack_into('>HIIIIHHIIHIBBI', out, 14, depth, root, leaf_records, first_leaf, last_leaf,
                     node_size, max_key, total_nodes, total_nodes - used_nodes, 0,
                     node_size * total_nodes, 0, btype_cmp, attributes)
    map_off, map_len = 248, node_size - 256
    if total_nodes > map_len * 8:
        sys.exit('ocean-devpayload: B-tree too large for the header map record')
    for i in range(used_nodes):
        out[map_off + i // 8] |= 0x80 >> (i % 8)
    for i, off in enumerate((14, 120, map_off, map_off + map_len)):
        struct.pack_into('>H', out, node_size - 2 * (i + 1), off)
    return bytes(out)


def pack_nodes(records, node_size):
    """Split RECORDS (in order) into node bodies: lists of records."""
    nodes, cur, used = [], [], 14 + 2
    for r in records:
        if used + len(r) + 2 > node_size:
            nodes.append(cur)
            cur, used = [], 14 + 2
        if 14 + 2 + len(r) + 2 > node_size:
            sys.exit('ocean-devpayload: catalog record larger than a node')
        cur.append(r)
        used += len(r) + 2
    if cur:
        nodes.append(cur)
    return nodes


def node_bytes(node_size, kind, height, recs, flink, blink):
    out = bytearray(node_size)
    struct.pack_into('>IIbBHH', out, 0, flink, blink, kind, height, len(recs), 0)
    off = 14
    for i, r in enumerate(recs):
        struct.pack_into('>H', out, node_size - 2 * (i + 1), off)
        out[off:off + len(r)] = r
        off += len(r)
    struct.pack_into('>H', out, node_size - 2 * (len(recs) + 1), off)
    return bytes(out)


def build_catalog(entries, total_nodes):
    """ENTRIES: sorted [(sortkey, key, data)]. Returns (bytes, header info)."""
    leaves = pack_nodes([k + d for _, k, d in entries], CAT_NODE)
    first_keys = []
    i = 0
    for leaf in leaves:
        first_keys.append(entries[i][1])
        i += len(leaf)
    levels = [leaves]                       # level 0 = leaves
    level_keys = [first_keys]
    while len(levels[-1]) > 1:
        idx_recs = []
        # child node numbers are assigned below; placeholder index = position
        for pos, key in enumerate(level_keys[-1]):
            idx_recs.append((key, pos))
        packed = pack_nodes([k + b'\0\0\0\0' for k, _ in idx_recs], CAT_NODE)
        keys, j, groups = [], 0, []
        for node in packed:
            groups.append(idx_recs[j:j + len(node)])
            keys.append(idx_recs[j][0])
            j += len(node)
        levels.append(groups)
        level_keys.append(keys)
    # number nodes: header 0, leaves 1.., then each index level
    numbers, n = [], 1
    for lvl in levels:
        numbers.append(list(range(n, n + len(lvl))))
        n += len(lvl)
    used = n
    if used > total_nodes:
        sys.exit('ocean-devpayload: catalog file too small')
    body = bytearray()
    for li, lvl in enumerate(levels):
        nums = numbers[li]
        for pos, node in enumerate(lvl):
            flink = nums[pos + 1] if pos + 1 < len(nums) else 0
            blink = nums[pos - 1] if pos else 0
            if li == 0:
                recs, kind = node, -1
            else:
                recs = [k + struct.pack('>I', numbers[li - 1][p]) for k, p in node]
                kind = 0
            body += node_bytes(CAT_NODE, kind, li + 1, recs, flink, blink)
    depth = len(levels)
    root = numbers[-1][0]
    hdr = btree_header_node(CAT_NODE, total_nodes, used, depth, root, len(entries),
                            numbers[0][0], numbers[0][-1], 516, 0xBC, 6)
    out = hdr + bytes(body)
    return out + b'\0' * (total_nodes * CAT_NODE - len(out))


def build(out_path, staging, name='OceanDev', size=None):
    check_name(name)
    root = scan(staging)
    now = int(os.environ.get('SOURCE_DATE_EPOCH', time.time())) + HFS_EPOCH
    cnid = FIRST_CNID
    nodes = list(walk(root))
    root.cnid = ROOT_CNID
    for n in nodes[1:]:
        n.cnid = cnid
        cnid += 1
    files = [n for n in nodes if not stat.S_ISDIR(n.mode)]
    folders = [n for n in nodes if stat.S_ISDIR(n.mode)]

    # catalog records
    entries = []
    for n in nodes:
        parent = ROOT_PARENT if n is root else n.parent.cnid
        nm = name if n is root else n.name
        if stat.S_ISDIR(n.mode):
            sub = sum(1 for c in n.children if stat.S_ISDIR(c.mode))
            rec = struct.pack('>hHII', FOLDER, HAS_FOLDER_COUNT, len(n.children), n.cnid) \
                + struct.pack('>5I', now, now, now, now, 0) + perms(n.mode) \
                + b'\0' * 32 + struct.pack('>II', 0, sub)
            ttype = FOLDER_THREAD
        else:
            rec = None                      # filled after allocation (needs extents)
            ttype = FILE_THREAD
        entries.append([sort_key(parent, nm), cat_key(parent, nm), rec, n])
        tn = u16name(nm)
        thread = struct.pack('>hhIH', ttype, 0, parent, len(tn) // 2) + tn
        entries.append([sort_key(n.cnid, ''), cat_key(n.cnid, ''), thread, None])
    rec_bytes = sum(len(e[1]) + (248 if e[2] is None else len(e[2])) + 2 for e in entries)
    cat_nodes = max(8, (rec_bytes * 2) // (CAT_NODE - 64) + 4)
    cat_blocks = cat_nodes * CAT_NODE // BLOCK
    ext_blocks = 4 * EXT_NODE // BLOCK
    attr_blocks = 2 * ATTR_NODE // BLOCK
    data_blocks = sum((len(f.data) + BLOCK - 1) // BLOCK for f in files)

    meta = 1 + ext_blocks + attr_blocks + cat_blocks + 1      # VH block, ..., AVH block
    need = (meta + data_blocks) * BLOCK
    fixed = size is not None
    if not fixed:
        size = need + need // 4 + 256 * 1024
    size = (size + ALIGN - 1) // ALIGN * ALIGN
    while True:
        total = size // BLOCK
        bm_blocks = (total + 8 * BLOCK - 1) // (8 * BLOCK)
        if meta + bm_blocks + data_blocks <= total:
            break
        if fixed:
            sys.exit(f'ocean-devpayload: --size {size} too small (need {need + bm_blocks * BLOCK})')
        size += ALIGN

    nxt = 1
    alloc_start, nxt = nxt, nxt + bm_blocks
    ext_start, nxt = nxt, nxt + ext_blocks
    attr_start, nxt = nxt, nxt + attr_blocks
    cat_start, nxt = nxt, nxt + cat_blocks
    for f in files:
        nb = (len(f.data) + BLOCK - 1) // BLOCK
        f.start = nxt if nb else 0
        nxt += nb
    used_blocks = nxt + 1                   # + the alternate header block
    if used_blocks > total:
        sys.exit('ocean-devpayload: internal size error')

    for e in entries:
        n = e[3]
        if e[2] is None:
            nb = (len(n.data) + BLOCK - 1) // BLOCK
            if stat.S_ISLNK(n.mode):
                finfo = b'slnkrhap' + b'\0' * 8
            else:
                finfo = b'\0' * 16
            e[2] = struct.pack('>hHII', FILE, THREAD_EXISTS, 0, n.cnid) \
                + struct.pack('>5I', now, now, now, now, 0) + perms(n.mode) \
                + finfo + b'\0' * 16 + struct.pack('>II', 0, 0) \
                + fork(len(n.data), n.start, nb) + fork(0, 0, 0)
            assert len(e[2]) == 248
    entries.sort(key=lambda e: e[0])
    catalog = build_catalog([(e[0], e[1], e[2]) for e in entries], cat_nodes)

    img = bytearray(size)
    # allocation bitmap
    bm = bytearray(bm_blocks * BLOCK)
    for b in list(range(used_blocks - 1)) + [total - 1]:
        bm[b // 8] |= 0x80 >> (b % 8)
    img[alloc_start * BLOCK:(alloc_start + bm_blocks) * BLOCK] = bm
    ext_nodes = ext_blocks * BLOCK // EXT_NODE
    img[ext_start * BLOCK:ext_start * BLOCK + EXT_NODE] = btree_header_node(
        EXT_NODE, ext_nodes, 1, 0, 0, 0, 0, 0, 10, 0, 2)
    attr_nodes = attr_blocks * BLOCK // ATTR_NODE
    img[attr_start * BLOCK:attr_start * BLOCK + ATTR_NODE] = btree_header_node(
        ATTR_NODE, attr_nodes, 1, 0, 0, 0, 0, 0, 266, 0, 6)
    img[cat_start * BLOCK:cat_start * BLOCK + len(catalog)] = catalog
    for f in files:
        img[f.start * BLOCK:f.start * BLOCK + len(f.data)] = f.data

    vh = struct.pack('>2sHIIIIIIIIIIIIIIIIIQ', b'HX', 5, 0x80000100, 0x31302E30, 0,
                     now, now, 0, now, len(files), len(folders) - 1, BLOCK, total,
                     total - used_blocks, nxt, 65536, 65536, cnid, 1, 1)
    vh += b'\0' * 32
    vh += fork(bm_blocks * BLOCK, alloc_start, bm_blocks, bm_blocks * BLOCK)
    vh += fork(ext_blocks * BLOCK, ext_start, ext_blocks, ext_blocks * BLOCK)
    vh += fork(cat_blocks * BLOCK, cat_start, cat_blocks, cat_blocks * BLOCK)
    vh += fork(attr_blocks * BLOCK, attr_start, attr_blocks, attr_blocks * BLOCK)
    vh += fork(0, 0, 0)
    assert len(vh) == 512
    img[1024:1536] = vh
    img[size - 1024:size - 512] = vh
    with open(out_path, 'wb') as f:
        f.write(img)
    return dict(size=size, files=len(files), folders=len(folders) - 1, used_blocks=used_blocks,
                total_blocks=total)


# ---- reader (for ls / extract / tests) ----

def read_image(path):
    b = open(path, 'rb').read()
    vh = b[1024:1536]
    sig, = struct.unpack_from('>2s', vh, 0)
    if sig not in (b'H+', b'HX'):
        sys.exit(f'{path}: not an HFS+ volume')
    bs, = struct.unpack_from('>I', vh, 40)

    def fork_extents(o):
        size, = struct.unpack_from('>Q', vh, o)
        ex = struct.unpack_from('>16I', vh, o + 16)
        data = b''.join(b[ex[2 * i] * bs:(ex[2 * i] + ex[2 * i + 1]) * bs] for i in range(8))
        return data[:size]
    cat = fork_extents(112 + 80 * 2)
    node_size, = struct.unpack_from('>H', cat, 14 + 18)
    first_leaf, = struct.unpack_from('>I', cat, 14 + 10)
    recs = []
    n = first_leaf
    while n:
        node = cat[n * node_size:(n + 1) * node_size]
        flink, _, kind, _, nrec = struct.unpack_from('>IIbBH', node, 0)
        assert kind == -1, f'node {n} is not a leaf'
        for i in range(nrec):
            off, = struct.unpack_from('>H', node, node_size - 2 * (i + 1))
            klen, parent, nlen = struct.unpack_from('>HIH', node, off)
            name = node[off + 8:off + 8 + 2 * nlen].decode('utf-16-be')
            d = off + 2 + klen
            rtype, = struct.unpack_from('>h', node, d)
            recs.append((parent, name, rtype, node[d:d + 248]))
        n = flink
    items = {}
    for parent, name, rtype, d in recs:
        if rtype == FOLDER:
            cnid, = struct.unpack_from('>I', d, 8)
            mode, = struct.unpack_from('>H', d, 32 + 10)
            items[cnid] = (parent, name, mode, None)
        elif rtype == FILE:
            cnid, = struct.unpack_from('>I', d, 8)
            mode, = struct.unpack_from('>H', d, 32 + 10)
            size, = struct.unpack_from('>Q', d, 88)
            start, cnt = struct.unpack_from('>II', d, 88 + 16)
            items[cnid] = (parent, name, mode, b[start * bs:start * bs + size])
    paths = {ROOT_CNID: ''}

    def path_of(c):
        if c in paths:
            return paths[c]
        parent, name, _, _ = items[c]
        paths[c] = path_of(parent) + '/' + name
        return paths[c]
    return [(path_of(c), items[c][2], items[c][3]) for c in sorted(items, key=path_of)
            if c != ROOT_CNID]


def ls(path):
    for p, mode, data in read_image(path):
        extra = ''
        if stat.S_ISLNK(mode):
            extra = ' -> ' + data.decode()
        size = '' if data is None else len(data)
        print(f'{stat.filemode(mode)} {size:>9} {p}{extra}')


def extract(path, dest):
    for p, mode, data in read_image(path):
        t = os.path.join(dest, p.lstrip('/'))
        if stat.S_ISDIR(mode):
            os.makedirs(t, exist_ok=True)
        elif stat.S_ISLNK(mode):
            os.symlink(data.decode(), t)
        else:
            with open(t, 'wb') as f:
                f.write(data)
            os.chmod(t, mode & 0o7777)


def main(argv):
    if len(argv) >= 3 and argv[0] == 'build':
        rest, name, size = argv[1:], 'OceanDev', None
        pos = []
        i = 0
        while i < len(rest):
            if rest[i] == '--name':
                name = rest[i + 1]
                i += 2
            elif rest[i] == '--size':
                size = int(rest[i + 1], 0)
                i += 2
            else:
                pos.append(rest[i])
                i += 1
        if len(pos) != 2 or not os.path.isdir(pos[1]):
            sys.exit(__doc__)
        info = build(pos[0], pos[1], name, size)
        print('ocean-devpayload: {} bytes, {} files, {} folders, {}/{} blocks used'.format(
            info['size'], info['files'], info['folders'], info['used_blocks'], info['total_blocks']))
    elif len(argv) == 2 and argv[0] == 'ls':
        ls(argv[1])
    elif len(argv) == 3 and argv[0] == 'extract':
        extract(argv[1], argv[2])
    else:
        sys.exit(__doc__)


if __name__ == '__main__':
    main(sys.argv[1:])
