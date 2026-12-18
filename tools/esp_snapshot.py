"""ESP snapshots for deploy records: a manifest of the whole archived tree, the
EFI/OC/config.plist it held, and a tar of only the files no earlier snapshot holds.

A snapshot of ESP archive STEM (esp-before for esp-before.tar) in directory D is
  D/STEM.manifest.json  every entry of the archive in its order: path, type, size, sha256,
                        mode, mtime, and for a file where its bytes are: `in`, the stem of
                        the snapshot whose delta holds them (relative to D, posix), and
                        `member`, their name in that delta
  D/STEM.delta.tar      the files whose content the base snapshot did not hold
  D/STEM.config.plist   EFI/OC/config.plist as archived (absent when the archive has none)
The base is the newest earlier snapshot in the same deploys directory. Its pointers are
copied, so every pointer is one hop: the delta it names holds the bytes. A pointer whose
delta is gone is not copied; that file goes into the new delta. The manifest is written
last, so a snapshot without one does not exist. Deleting a deploy record whose delta later
snapshots point into breaks them: `compact-deploy-records.py check` lists such records."""
import hashlib
import io
import json
import os
import pathlib
import posixpath
import tarfile

FORMAT = 1
MANIFEST, DELTA, CONFIG = '.manifest.json', '.delta.tar', '.config.plist'
OC_CONFIG = 'EFI/OC/config.plist'


class SnapshotError(Exception):
    pass


def paths(directory, stem):
    d = pathlib.Path(directory)
    return d / (stem + MANIFEST), d / (stem + DELTA), d / (stem + CONFIG)


def sums(entries):
    """The tree hash: sha256 of `<sha256>  <path>` lines of the files in archive order."""
    text = ''.join(f"{e['sha256']}  {e['path']}\n" for e in entries if e['type'] == 'file')
    return hashlib.sha256(text.encode()).hexdigest()


def load(manifest_path):
    data = json.loads(pathlib.Path(manifest_path).read_text())
    if data.get('format') != FORMAT:
        raise SnapshotError(f'{manifest_path}: unknown snapshot format {data.get("format")!r}')
    return data


def base_for(record, stem='esp-before'):
    """The newest snapshot of a deploy record named before RECORD in RECORD's directory."""
    record = pathlib.Path(record)
    for other in sorted(record.parent.iterdir(), reverse=True):
        if other.name < record.name and other.is_dir():
            manifest = paths(other, stem)[0]
            if manifest.is_file():
                return manifest
    return None


def _holder(directory, ref):
    return (pathlib.Path(directory) / (ref + DELTA)).resolve()


def _index(base_manifest, directory):
    """{sha256: (ref relative to DIRECTORY, member)} for the base's files whose delta exists."""
    if base_manifest is None:
        return {}
    base_manifest = pathlib.Path(base_manifest)
    base = load(base_manifest)
    out, alive = {}, {}
    for e in base['entries']:
        if e['type'] != 'file' or e['sha256'] in out:
            continue
        delta = _holder(base_manifest.parent, e['in'])
        if delta not in alive:
            alive[delta] = delta.is_file()
        if alive[delta]:
            ref = os.path.relpath(delta.parent, pathlib.Path(directory).resolve())
            stem = delta.name[:-len(DELTA)]
            out[e['sha256']] = (posixpath.join(*pathlib.Path(ref).parts, stem) if ref != '.' else stem, e['member'])
    return out


def _safe(name):
    parts = pathlib.PurePosixPath(name).parts
    if name.startswith('/') or '..' in parts:
        raise SnapshotError(f'unsafe path in ESP archive: {name}')


def write(directory, stem, archive, base_manifest=None, source=None):
    """Snapshot ARCHIVE (bytes or a readable binary file of an ESP tar) as STEM in DIRECTORY,
    deduplicated against BASE_MANIFEST. Returns the manifest dict."""
    directory = pathlib.Path(directory)
    manifest_path, delta_path, config_path = paths(directory, stem)
    index = _index(base_manifest, directory)
    fileobj = io.BytesIO(archive) if isinstance(archive, (bytes, bytearray)) else archive
    tmp = delta_path.with_name(delta_path.name + '.partial')
    try:
        return _write(directory, stem, fileobj, index, base_manifest, source, tmp)
    finally:
        tmp.unlink(missing_ok=True)
        manifest_path.with_name(manifest_path.name + '.partial').unlink(missing_ok=True)


def _write(directory, stem, fileobj, index, base_manifest, source, tmp):
    manifest_path, delta_path, config_path = paths(directory, stem)
    entries, stored, config = [], 0, None
    with tarfile.open(fileobj=fileobj, mode='r|') as src, tarfile.open(tmp, 'w', format=tarfile.PAX_FORMAT) as delta:
        for m in src:
            _safe(m.name)
            entry = {'path': m.name, 'mode': m.mode, 'mtime': m.mtime}
            if m.isdir():
                entries.append({**entry, 'type': 'dir'})
                continue
            if not m.isreg():
                raise SnapshotError(f'{m.name}: only files and directories are archived from the ESP')
            data = src.extractfile(m).read()
            digest = hashlib.sha256(data).hexdigest()
            if m.name.rstrip('/') == OC_CONFIG:
                config = data
            if digest not in index:
                info = tarfile.TarInfo(m.name)
                info.size, info.mode, info.mtime = len(data), m.mode, m.mtime
                delta.addfile(info, io.BytesIO(data))
                index[digest] = (stem, m.name)
                stored += len(data)
            ref, member = index[digest]
            entries.append({**entry, 'type': 'file', 'size': len(data), 'sha256': digest, 'in': ref, 'member': member})
    os.replace(tmp, delta_path)
    if config is not None:
        config_path.write_bytes(config)
    manifest = {'format': FORMAT, 'source': source, 'base': os.path.relpath(base_manifest, directory) if base_manifest else None,
                'tree_sha256': sums(entries), 'files': sum(e['type'] == 'file' for e in entries),
                'size': sum(e.get('size', 0) for e in entries), 'delta_files': sum(e.get('in') == stem for e in entries),
                'delta_bytes': stored, 'entries': entries}
    tmp = manifest_path.with_name(manifest_path.name + '.partial')
    tmp.write_text(json.dumps(manifest, indent=0) + '\n')
    os.replace(tmp, manifest_path)
    return manifest


class _Deltas:
    def __init__(self):
        self.open = {}

    def read(self, directory, ref, member):
        path = _holder(directory, ref)
        if path not in self.open:
            if not path.is_file():
                raise SnapshotError(f'{path} is missing')
            self.open[path] = tarfile.open(path)
        archive = self.open[path]
        try:
            return archive.extractfile(archive.getmember(member)).read()
        except KeyError:
            raise SnapshotError(f'{path} has no {member}') from None

    def close(self):
        for archive in self.open.values():
            archive.close()


def iter_files(manifest_path):
    """(entry, bytes or None for a directory) for every entry, each file checked against its hash."""
    manifest_path = pathlib.Path(manifest_path)
    snapshot = load(manifest_path)
    deltas = _Deltas()
    try:
        for e in snapshot['entries']:
            if e['type'] == 'dir':
                yield e, None
                continue
            data = deltas.read(manifest_path.parent, e['in'], e['member'])
            if len(data) != e['size'] or hashlib.sha256(data).hexdigest() != e['sha256']:
                raise SnapshotError(f"{e['path']}: the bytes in {e['in']}{DELTA} do not match the manifest")
            yield e, data
    finally:
        deltas.close()


def files(manifest_path):
    """{path: bytes} of every file in the snapshot."""
    return {e['path']: data for e, data in iter_files(manifest_path) if data is not None}


def rebuild_tar(manifest_path, out):
    """Write the archived tree back as a tar to OUT (a path or binary file)."""
    with tarfile.open(out, 'w') if isinstance(out, (str, os.PathLike)) else tarfile.open(fileobj=out, mode='w') as archive:
        for e, data in iter_files(manifest_path):
            info = tarfile.TarInfo(e['path'])
            info.mode, info.mtime = e['mode'], e['mtime']
            if data is None:
                info.type = tarfile.DIRTYPE
                archive.addfile(info)
            else:
                info.size = len(data)
                archive.addfile(info, io.BytesIO(data))


def extract(manifest_path, dest):
    """Rebuild the archived tree under DEST (which must not exist)."""
    dest = pathlib.Path(dest)
    dest.mkdir(parents=True, exist_ok=False)
    for e, data in iter_files(manifest_path):
        _safe(e['path'])
        target = dest / e['path']
        if data is None:
            target.mkdir(parents=True, exist_ok=True)
        else:
            target.parent.mkdir(parents=True, exist_ok=True)
            target.write_bytes(data)


def tar_sums(archive):
    """The tree hash and entry list (path, type) of an ESP tar, for comparing with a snapshot."""
    fileobj = io.BytesIO(archive) if isinstance(archive, (bytes, bytearray)) else archive
    entries = []
    with tarfile.open(fileobj=fileobj, mode='r|') as src:
        for m in src:
            if m.isdir():
                entries.append({'path': m.name, 'type': 'dir'})
            else:
                data = src.extractfile(m).read()
                entries.append({'path': m.name, 'type': 'file', 'sha256': hashlib.sha256(data).hexdigest()})
    return sums(entries), [(e['path'], e['type']) for e in entries]


def verify(manifest_path, tree_sha256, layout=None):
    """Rebuild every file and check the tree hash (and the (path, type) layout when given)."""
    snapshot = load(manifest_path)
    rebuilt = [{**e, 'sha256': hashlib.sha256(data).hexdigest()} if data is not None else e
               for e, data in iter_files(manifest_path)]
    if sums(rebuilt) != tree_sha256 or snapshot['tree_sha256'] != tree_sha256:
        raise SnapshotError(f'{manifest_path}: the rebuilt tree does not hash like the archive')
    if layout is not None and [(e['path'], e['type']) for e in rebuilt] != layout:
        raise SnapshotError(f'{manifest_path}: the rebuilt tree lists other entries than the archive')
