#!/usr/bin/env python3
"""Convert the whole-ESP tars surface.py used to write into snapshots (tools/esp_snapshot.py):
a manifest, the archived EFI/OC/config.plist and a delta tar of the files no earlier snapshot
holds. Each converted tree is rebuilt from the snapshot and must hash like the tar before
the tar is deleted.

  compact-deploy-records.py [scan]        dry run: list the tars and the projected savings
  compact-deploy-records.py scan --apply  convert them
  compact-deploy-records.py check         rebuild every snapshot and list broken ones
  compact-deploy-records.py extract MANIFEST DEST [--tar]   rebuild one tree (or tar) at DEST

The tars: private/deploys/*/esp-before.tar (install, rotate, prune), every other esp-*.tar
under private/, and with --pulls the esp.tar `surface.py pull` leaves next to its extracted
EFI/. Deploy records are converted oldest first, each against the newest earlier deploy
snapshot; a tar outside private/deploys is converted against the newest deploy snapshot
older than the tar, so deploy records never point into other directories."""
import argparse
import datetime
import hashlib
import importlib.util
import pathlib
import sys
import tarfile

ROOT = pathlib.Path(__file__).resolve().parent.parent
spec = importlib.util.spec_from_file_location('esp_snapshot', pathlib.Path(__file__).with_name('esp_snapshot.py'))
snap = importlib.util.module_from_spec(spec)
spec.loader.exec_module(snap)


def stem_of(tar):
    return tar.name[:-len('.tar')]


def record_time(record):
    try:
        return datetime.datetime.strptime(record.name[:15], '%Y%m%dT%H%M%S').timestamp()
    except ValueError:
        return record.stat().st_mtime


def candidates(private, pulls):
    deploys = private / 'deploys'
    ours = sorted(deploys.glob('*/esp-*.tar')) if deploys.is_dir() else []
    others = []
    for tar in sorted(private.rglob('esp*.tar')):
        if tar in ours or tar.name.endswith(snap.DELTA) or deploys in tar.parents:
            continue
        if tar.name.startswith('esp-') or (pulls and tar.name == 'esp.tar' and (tar.parent / 'EFI').is_dir()):
            others.append(tar)
    return ours, sorted(others, key=lambda t: t.stat().st_mtime)


def block(size):
    return 512 + (size + 511) // 512 * 512


class Plan:
    """Projected (dry run) or real conversion, sharing the dedupe rule of esp_snapshot.write."""

    def __init__(self, apply):
        self.apply = apply
        self.known = {}  # deploy record dir -> set of sha256 its snapshot can resolve (dry run)
        self.order = []  # deploy record dirs with a snapshot, by name

    def scan_existing(self, deploys):
        for manifest in sorted(deploys.glob('*/*' + snap.MANIFEST)):
            self.known[manifest.parent] = {e['sha256'] for e in snap.load(manifest)['entries'] if e['type'] == 'file'}
            self.order.append(manifest.parent)
        self.order.sort(key=lambda d: d.name)

    def base(self, before_name=None, before_time=None):
        for d in reversed(self.order):
            if (before_name is not None and d.name < before_name) or (before_time is not None and record_time(d) <= before_time):
                return d
        return None

    def convert(self, tar, base_dir):
        stem = stem_of(tar)
        base_manifest = (next(iter(sorted(base_dir.glob('*' + snap.MANIFEST))), None)) if base_dir else None
        if self.apply:
            if snap.paths(tar.parent, stem)[0].exists():
                raise snap.SnapshotError(f'{tar} already has a snapshot next to it')
            try:
                with open(tar, 'rb') as f:
                    manifest = snap.write(tar.parent, stem, f, base_manifest, source=tar.name)
                with open(tar, 'rb') as f:
                    tree, layout = snap.tar_sums(f)
                snap.verify(snap.paths(tar.parent, stem)[0], tree, layout)
            except BaseException:
                for path in snap.paths(tar.parent, stem):
                    path.unlink(missing_ok=True)
                raise
            tar.unlink()
            shas = {e['sha256'] for e in manifest['entries'] if e['type'] == 'file'}
            return manifest['delta_bytes'], sum(block(e['size']) for e in manifest['entries']
                                                if e.get('in') == stem) + 1024, shas
        seen = set(self.known.get(base_dir, ()))
        stored, delta, shas = 0, 1024, set()
        with tarfile.open(tar, 'r|') as src:
            for m in src:
                if not m.isreg():
                    continue
                digest = hashlib.sha256(src.extractfile(m).read()).hexdigest()
                shas.add(digest)
                if digest not in seen:
                    seen.add(digest)
                    stored += m.size
                    delta += block(m.size)
        return stored, delta, shas


def human(n):
    return f'{n / 1e9:.2f} GB' if n >= 1e8 else f'{n / 1e6:.1f} MB'


def scan(private, apply, pulls, verbose):
    deploys = private / 'deploys'
    plan = Plan(apply)
    plan.scan_existing(deploys)
    ours, others = candidates(private, pulls)
    total_before = total_after = 0
    for group, tars in (('deploys', ours), ('other', others)):
        before = after = 0
        for tar in tars:
            size = tar.stat().st_size
            if group == 'deploys':
                base_dir = plan.base(before_name=tar.parent.name)
            else:
                base_dir = plan.base(before_time=tar.stat().st_mtime)
            stored, delta, shas = plan.convert(tar, base_dir)
            manifest_bytes = 200 * len(shas) + 4096  # about 200 bytes per manifest entry
            after_size = delta + manifest_bytes
            before += size
            after += after_size
            if group == 'deploys':
                plan.known[tar.parent] = shas
                plan.order.append(tar.parent)
                plan.order.sort(key=lambda d: d.name)
            if verbose:
                print(f'{tar.relative_to(private)}: {human(size)} -> {human(after_size)}'
                      f' (base {base_dir.name if base_dir else "none"})')
        print(f'{group}: {len(tars)} tars, {human(before)} -> {human(after)}, saves {human(before - after)}')
        total_before += before
        total_after += after
    print(('converted' if apply else 'dry run (nothing changed); with --apply')
          + f': {human(total_before)} -> {human(total_after)}, saves {human(total_before - total_after)}')


def check(private):
    bad = 0
    for manifest in sorted(private.rglob('*' + snap.MANIFEST)):
        try:
            snap.verify(manifest, snap.load(manifest)['tree_sha256'])
        except (snap.SnapshotError, OSError) as error:
            bad += 1
            print(f'broken: {manifest.relative_to(private)}: {error}')
    print(f'{bad} broken snapshots')
    return 1 if bad else 0


def main():
    parser = argparse.ArgumentParser(description=__doc__, formatter_class=argparse.RawDescriptionHelpFormatter)
    parser.add_argument('--private', type=pathlib.Path, default=ROOT / 'private')
    sub = parser.add_subparsers(dest='command')
    sc = sub.add_parser('scan')
    sc.add_argument('--apply', action='store_true', help='convert and delete the tars (default: dry run)')
    sc.add_argument('--pulls', action='store_true', help='also the esp.tar files surface.py pull wrote')
    sc.add_argument('-v', '--verbose', action='store_true')
    sub.add_parser('check')
    ex = sub.add_parser('extract')
    ex.add_argument('manifest', type=pathlib.Path)
    ex.add_argument('dest', type=pathlib.Path)
    ex.add_argument('--tar', action='store_true', help='write DEST as a tar instead of a tree')
    args = parser.parse_args()
    if args.command == 'check':
        return check(args.private)
    if args.command == 'extract':
        if args.tar:
            if args.dest.exists():
                sys.exit(f'{args.dest} exists')
            snap.rebuild_tar(args.manifest, args.dest)
        else:
            snap.extract(args.manifest, args.dest)
        return 0
    scan(args.private, getattr(args, 'apply', False), getattr(args, 'pulls', False), getattr(args, 'verbose', False))
    return 0


if __name__ == '__main__':
    sys.exit(main())
