#!/usr/bin/env python3
"""Host-only installed-helper image builder. No adb, fastboot or storage writes.

Rebuild a known APFS system from its byte-verified source tree, embed the
qualified helper image at /hakios and build a read-only mount bootstrap. This
does NOT install a bootloader, create a data volume, or authorize a phone write.
All output goes into a NEW directory; input images/trees are never modified.
"""
import argparse
import hashlib
import json
import os
from pathlib import Path
import stat
import sys

REPO = Path(__file__).resolve().parents[2]
sys.path.insert(0, str(REPO / 'tools/apfs'))
import apfs
import mkapfs


def sha(path):
    with open(path, 'rb') as f:
        return hashlib.file_digest(f, 'sha256').hexdigest()


def dump(path, value):
    path.write_text(json.dumps(value, indent=2, sort_keys=True) + '\n')


def source_tree(image, directory, inventory, extract=False):
    """Use the APFS metadata, never host uid/gid; verify every source byte."""
    c = apfs.Container(str(image))
    try:
        v = apfs.pick_volume(c, None)
        ri = v.inode(apfs.ROOT_DIR_INO_NUM)
        root = mkapfs.Node('', ri.mode); root.uid = ri.owner; root.gid = ri.group
        nodes = {'': root}
        for path, _, fid, _ in apfs.walk(v, apfs.ROOT_DIR_INO_NUM):
            rel = path.lstrip('/'); i = v.inode(fid)
            assert rel and all(p not in ('', '.', '..') for p in rel.split('/')), rel
            unsupported = set(i.xattrs) - {'com.apple.fs.symlink', 'com.apple.decmpfs', 'com.apple.ResourceFork'}
            assert not unsupported, (path, unsupported)
            target = directory / rel
            if extract: target.parent.mkdir(parents=True, exist_ok=True)
            row = dict(mode=i.mode, uid=i.owner, gid=i.group)
            if i.is_dir:
                if extract: target.mkdir(exist_ok=True)
                else: assert target.is_dir() and not target.is_symlink(), path
                node = mkapfs.Node(target.name, i.mode)
            elif i.is_reg:
                data = i.contents(); row.update(size=len(data), sha256=hashlib.sha256(data).hexdigest())
                if extract: target.write_bytes(data)
                else: assert target.is_file() and not target.is_symlink() and sha(target) == row['sha256'], path
                node = mkapfs.Node(target.name, i.mode, source=str(target))
            else:
                assert i.is_link, path
                link = i.symlink_target_bytes(); row['target'] = os.fsdecode(link)
                if extract: target.symlink_to(os.fsdecode(link))
                else: assert target.is_symlink() and os.fsencode(os.readlink(target)) == link, path
                node = mkapfs.Node(target.name, i.mode, target=link)
            node.uid, node.gid = i.owner, i.group
            nodes[str(Path(rel).parent) if '/' in rel else ''].children[target.name] = node
            nodes[rel] = node; inventory['/' + rel] = row
        if not extract:
            assert {str(p.relative_to(directory)) for p in directory.rglob('*')} == set(nodes) - {''}
        return root
    finally:
        c.close()


def inventory_tree(root):
    out = {}
    def walk(node, prefix):
        for name, child in sorted(node.children.items()):
            path = prefix + '/' + name
            row = dict(mode=child.mode, uid=child.uid, gid=child.gid)
            if stat.S_ISREG(child.mode): row.update(size=os.path.getsize(child.source), sha256=sha(child.source))
            elif stat.S_ISLNK(child.mode): row['target'] = os.fsdecode(child.target)
            else: walk(child, path)
            out[path] = row
    walk(root, '')
    return out


def image_inventory(image):
    out = {}; c = apfs.Container(str(image))
    try:
        v = apfs.pick_volume(c, None)
        for path, _, fid, _ in apfs.walk(v, apfs.ROOT_DIR_INO_NUM):
            i = v.inode(fid); row = dict(mode=i.mode, uid=i.owner, gid=i.group)
            if i.is_reg:
                data = i.contents(); row.update(size=len(data), sha256=hashlib.sha256(data).hexdigest())
            elif i.is_link: row['target'] = os.fsdecode(i.symlink_target_bytes())
            else: assert i.is_dir, path
            out[path] = row
        return out
    finally:
        c.close()


def build(image, name, root, compress):
    spool_path = image.with_suffix('.spool')
    with spool_path.open('x+b') as spool:
        v = mkapfs.Volume(0, name, root, compress, 1683900000 * 1000000000, spool, ['hakios/fw'])
        c = mkapfs.Container([v], 256, image.name); c.layout(); c.write(str(image))
    spool_path.unlink()  # only our closed build spool, never an input


def main():
    p = argparse.ArgumentParser(description=__doc__)
    for name in ('system', 'system-tree', 'helpers', 'programs', 'output'):
        p.add_argument('--' + name, type=Path, required=True)
    p.add_argument('--max-system-bytes', type=int, default=7 * 1024**3)
    a = p.parse_args()
    for path in (a.system, a.helpers): assert path.is_file()
    assert a.system_tree.is_dir() and a.programs.is_dir()
    # The cap protects the compact settings at 7 GiB on this POCO. No resizing.
    assert 0 < a.max_system_bytes <= 7 * 1024**3
    for n in ('init', 'stage0system', 'stage0installed'):
        assert (a.programs / n).is_file()
    a.output.mkdir(parents=False, exist_ok=False)
    inputs = {str(path.resolve()): sha(path) for path in (a.system, a.helpers, *(a.programs / n for n in ('init', 'stage0system', 'stage0installed')))}
    dump(a.output / 'inputs.json', inputs)
    before = {}; print('Verifying every source-system byte and metadata...', flush=True)
    root = source_tree(a.system, a.system_tree, before)
    assert 'hakios' in root.children and not root.children['hakios'].children
    assert 'fw' not in root.children
    assert 'launchd.darwin' in root.children['sbin'].children
    helper_before = {}; helper_dir = a.output / 'helpers'; helper_dir.mkdir()
    helpers = source_tree(a.helpers, helper_dir, helper_before, extract=True)
    old_mountpoint = root.children['hakios']
    helpers.mode, helpers.uid, helpers.gid = old_mountpoint.mode, old_mountpoint.uid, old_mountpoint.gid
    helpers.name = 'hakios'; root.children['hakios'] = helpers
    helpers.children['sbin'].children['init'].source = str(a.programs / 'init')
    marker = a.output / 'system-helpers'; marker.write_text('hakios-system-helpers-v1\n')
    helpers.children['etc'].children['system-helpers'] = mkapfs.Node('system-helpers', stat.S_IFREG | 0o644, source=str(marker))
    root.children['sbin'].children['launchd'] = mkapfs.Node('launchd', stat.S_IFREG | 0o755, source=str(a.programs / 'stage0installed'))
    root.children['fw'] = mkapfs.Node('fw', stat.S_IFLNK | 0o777, target=b'/hakios/fw')
    expected = inventory_tree(root)
    removed = sorted(before.keys() - expected.keys())
    changed = sorted(k for k in before.keys() & expected.keys() if before[k] != expected[k])
    assert not removed and changed == ['/sbin/launchd'], (removed, changed)
    assert all(k == '/fw' or k.startswith('/hakios/') for k in expected.keys() - before.keys())
    dump(a.output / 'system-before.json', before)
    dump(a.output / 'helpers-before.json', helper_before)
    dump(a.output / 'system-expected.json', expected)
    dump(a.output / 'system-delta.json', dict(changed=changed, removed=removed, added=sorted(expected.keys() - before.keys())))
    image = a.output / 'system-installed.apfs'
    print('Building read-only system with embedded helpers...', flush=True)
    build(image, 'System', root, True)
    assert image.stat().st_size <= a.max_system_bytes, 'System image overlaps protected settings boundary'
    print('Reading every output-system byte and metadata back...', flush=True)
    assert image_inventory(image) == expected
    # Early firmware remains in a distinct boot volume: the current GPU startup
    # reads it directly from md0/md1 before the root system has been mounted.
    early = mkapfs.Node('', stat.S_IFDIR | 0o755)
    early.children['fw'] = helpers.children['fw']
    for name in ('dev', 'flash', 'hakios', 'private'):
        early.children[name] = mkapfs.Node(name, stat.S_IFDIR | 0o755)
    early.children['private'].children['preboot'] = mkapfs.Node('preboot', stat.S_IFDIR | 0o755)
    sbin = mkapfs.Node('sbin', stat.S_IFDIR | 0o755)
    sbin.children['launchd'] = mkapfs.Node('launchd', stat.S_IFREG | 0o755, source=str(a.programs / 'stage0system'))
    early.children['sbin'] = sbin
    bootstrap = a.output / 'bootstrap.apfs'; build(bootstrap, 'Boot', early, False)
    assert image_inventory(bootstrap) == inventory_tree(early)
    assert all(sha(Path(path)) == digest for path, digest in inputs.items()), 'An input changed during the build'
    dump(a.output / 'result.json', dict(host_only=True, phone_written=False, device_tested=False,
        full_data_persistence=False, automatic_ios_boot=False, required_boot_args=['system_helpers=1', 'root_apfs=ufs_darwin'],
        retain_current_compact_settings_policy=True, system=dict(size=image.stat().st_size, sha256=sha(image)),
        bootstrap=dict(size=bootstrap.stat().st_size, sha256=sha(bootstrap)),
        total_system_entries=len(expected), all_source_and_output_bytes_verified=True))
    print('Host image and bootstrap byte verification PASS; NOT installed or device-tested.', flush=True)


if __name__ == '__main__':
    main()
