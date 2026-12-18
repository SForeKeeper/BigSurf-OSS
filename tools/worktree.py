#!/usr/bin/env python3
"""Per-agent worktrees for offline work that runs beside the coordinator.

  new NAME [REV]   a detached worktree at .worktrees/NAME (REV defaults to HEAD). Its build/ holds the
                   KDK, toolchain and dependency inputs linked from the main checkout, and its private/
                   is a link to the main checkout's (access file, evidence, baseline). A worker builds
                   there without touching the coordinator's checkout or another worker's build output.
  list             each worktree with its commit, its size and whether it has uncommitted changes
  clean NAME       remove that worktree; it refuses while it has uncommitted changes unless --force
  prune            drop registrations whose directory is gone (git worktree prune)

Only .worktrees/ is written. The main checkout's build/ and private/ are read through links, never
modified. Run with python3 -I.
"""
import fnmatch
import importlib.util
import os
import pathlib
import shutil
import subprocess
import sys

ROOT = pathlib.Path(__file__).resolve().parent.parent
WORKTREES = ROOT / '.worktrees'


def die(message):
    sys.exit('worktree: ' + message)


def fixed_inputs():
    """The build/ entries that are toolchain, KDK and dependency trees, never a build's own output."""
    spec = importlib.util.spec_from_file_location('prune_build', ROOT / 'tools/prune-build.py')
    module = importlib.util.module_from_spec(spec)
    spec.loader.exec_module(module)
    return module.FIXED_INPUTS


def git(*args, cwd=ROOT, check=True):
    result = subprocess.run(['git', *args], cwd=str(cwd), capture_output=True, text=True)
    if check and result.returncode != 0:
        die(f'git {" ".join(args)} failed: {result.stderr.strip() or result.stdout.strip()}')
    return result


def link_inputs(dest):
    """Point the worktree's build/ at the main checkout's fixed inputs, and private/ at the main private/."""
    build = dest / 'build'
    build.mkdir(exist_ok=True)
    source = ROOT / 'build'
    linked = []
    patterns = fixed_inputs()
    for entry in sorted(source.iterdir()) if source.is_dir() else []:
        if any(fnmatch.fnmatch(entry.name, pattern) for pattern in patterns):
            link = build / entry.name
            if not link.exists():
                link.symlink_to(entry.resolve(), target_is_directory=entry.is_dir())
                linked.append(entry.name)
    private = dest / 'private'
    if not private.exists():
        private.symlink_to((ROOT / 'private').resolve(), target_is_directory=True)
    return linked


def new(name, rev='HEAD'):
    if not name or name in ('.', '..') or '/' in name or name.startswith('.'):
        die(f'invalid worktree name: {name!r}')
    dest = WORKTREES / name
    if dest.exists():
        die(f'{dest} already exists; clean {name} first')
    WORKTREES.mkdir(exist_ok=True)
    commit = git('rev-parse', '--short', rev).stdout.strip()
    git('worktree', 'add', '--detach', str(dest), rev)
    linked = link_inputs(dest)
    print(f'{dest} at {commit}')
    print(f'linked build inputs: {", ".join(linked) if linked else "none"}')
    print(f'private -> {(ROOT / "private")}')


def worktrees():
    """Every registered worktree whose path is under .worktrees/."""
    entries = []
    record = {}
    for line in git('worktree', 'list', '--porcelain').stdout.splitlines():
        if line.startswith('worktree '):
            if record:
                entries.append(record)
            record = {'path': pathlib.Path(line.split(' ', 1)[1])}
        elif line.startswith('HEAD '):
            record['head'] = line.split(' ', 1)[1][:7]
        elif line.startswith('branch '):
            record['branch'] = line.split(' ', 1)[1]
        elif line.startswith('detached'):
            record['branch'] = 'detached'
        elif line.startswith('prunable'):
            record['prunable'] = True
    if record:
        entries.append(record)
    return [entry for entry in entries if WORKTREES.resolve() in entry['path'].parents]


def size(path):
    total = 0
    for directory, _, files in os.walk(path):
        for name in files:
            try:
                total += (pathlib.Path(directory) / name).lstat().st_size
            except OSError:
                pass
    return total


def listing():
    entries = worktrees()
    if not entries:
        print(f'no worktrees under {WORKTREES}')
        return
    for entry in entries:
        path = entry['path']
        if entry.get('prunable') or not path.exists():
            print(f'{path.name:32s} prunable (run prune)')
            continue
        dirty = git('status', '--porcelain', cwd=path).stdout.strip()
        print(f"{path.name:32s} {entry.get('head', '?'):8s} {entry.get('branch', '?'):10s} "
              f"{size(path) / 1e6:8.0f} MB {'dirty' if dirty else 'clean'}")


def clean(name, force=False):
    dest = WORKTREES / name
    if not dest.exists():
        git('worktree', 'prune')
        print(f'{dest} was not there; pruned stale registrations')
        return
    dirty = git('status', '--porcelain', cwd=dest).stdout.strip()
    if dirty and not force:
        die(f'{name} has uncommitted changes; commit them in it, or clean {name} --force to discard')
    git('worktree', 'remove', '--force', str(dest))
    print(f'removed {dest}')


def main():
    if len(sys.argv) < 2:
        die(__doc__)
    command, *rest = sys.argv[1:]
    if command == 'new':
        if not rest or len(rest) > 2:
            die('usage: new NAME [REV]')
        new(rest[0], rest[1] if len(rest) > 1 else 'HEAD')
    elif command == 'list':
        listing()
    elif command == 'clean':
        force = '--force' in rest
        names = [name for name in rest if name != '--force']
        if len(names) != 1:
            die('usage: clean NAME [--force]')
        clean(names[0], force)
    elif command == 'prune':
        git('worktree', 'prune')
        print('pruned worktree registrations whose directory is gone')
    else:
        die(__doc__)


if __name__ == '__main__':
    main()
