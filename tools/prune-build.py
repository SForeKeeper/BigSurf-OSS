#!/usr/bin/env python3
"""Prune old build/ output directories (`bigsurf.py prune-local`). Lists by default; --apply deletes.

Per component (the longest config/components.json id the name starts with, else the name's first word:
xe-741-003 -> xe, va-enc780-helper-001 -> va, audio-auxkc-1f2e3d4c-mac -> audio-auxkc) the newest --keep
directories stay (default 3). Every build-*.py needs a new --output and nothing removed the old ones.
Also kept, whatever their age, a directory named by:
  installed   private/bigsurf-installs.json (what bigsurf.py installed), and the build directory whose kit.json
              names the kit of the newest private/deploys record
  fallback    the kits in the four ESP fallback slots: the newest deploy record's fallbacks.json lists them (the
              local copy of the slots' fallback.json); their deploy records, the base_kit records those name, and
              the build directories whose kit.json names such a kit
  manifest    a kit manifest: kit.json, manifest.json or bigsurf-build.json at the top of a build directory that
              stays (so a kept kit keeps the builds it was made from), and private/platform/provision-manifest*.json
  receipt     a helper receipt (private/helper-receipts/*.json: its script and host-run log)
  commit      build/<name> in the last 200 commit messages
  input       a tracked script, build file or document as build/<name> without a numeric suffix, plus the fixed
              list below (toolchains, KDK, dependency trees)
*.work and *.failed directories younger than a day stay. Only directories directly under build/ are removed.
private/ is not pruned here: each run's agent clears its own run folder (`surface.py clean-run`). Its largest run
directories are listed with their sizes.
Run with: python3 -I tools/bigsurf.py prune-local [--apply] [--keep N]   (or tools/prune-build.py itself)
"""
import argparse, json, re, shutil, subprocess, sys, time
from pathlib import Path

ROOT = Path(__file__).resolve().parents[1]
FIXED_INPUTS = ("kdk-25G241*", "be201-userspace-25G241", "llvm", "typecover-deps", "package-diag-deps",
                "src-cache", "vulkan-src-cache", "oc", "be201-wifi-deps", "mesa", "*-deps", "*-deps-*",
                "*toolchain*", "*-venv")
REF = re.compile(r"build/([A-Za-z0-9_.+-]+)")
TEXT = {".json", ".txt", ".log", ".md", ".sh", ".py", ".nsh", ".out"}


def component_ids(root):
    try:
        data = json.loads((root / "config" / "components.json").read_text())
    except (OSError, ValueError):
        return ()
    return tuple(data.get("components", data))


def component(name, ids=()):
    """The component a build directory belongs to: the longest id in IDS it starts with, else its first word."""
    for ext in (".work", ".failed"):
        if name.endswith(ext):
            name = name[:-len(ext)]
    known = max((i for i in ids if name == i or name.startswith(i + "-")), key=len, default=None)
    return known or re.split(r"[-_.]", name, maxsplit=1)[0]


def refs(text, existing):
    out = set()
    for m in REF.findall(text):
        for cand in (m, m.rstrip("."), re.sub(r"\.(out|log)$", "", m.rstrip("."))):
            if cand in existing:
                out.add(cand)
    return out


def source_files(root):
    """The tracked scripts, build files and documents (userspace/BigSurfMetal/build.py names its toolchain as
    build/bigsurfmetal-toolchain); tools/*.py where ROOT is not a git checkout."""
    r = subprocess.run(["git", "-C", str(root), "ls-files", "-z", "--", "*.py", "*.sh", "*.md", "*.mk", "*.cmake",
                        "Makefile", "CMakeLists.txt"], capture_output=True, text=True)
    if r.returncode:
        return sorted((root / "tools").glob("*.py"))
    return [root / n for n in r.stdout.split("\0") if n and not n.startswith("tools/tests/")]


def input_dirs(root, existing):
    keep = set()
    for pat in FIXED_INPUTS:
        keep.update(n for n in existing if Path(n).match(pat))
    for f in source_files(root):
        try:
            text = f.read_text(errors="replace") if f.stat().st_size < 4_000_000 else ""
        except OSError:
            continue
        # build/NAME and "build" / "NAME" spellings
        for n in refs(text, existing) | refs(re.sub(r'"build"\s*/\s*"', "build/", text), existing):
            if not re.search(r"-\d+$", n):
                keep.add(n)
    return keep


def read_json(path):
    try:
        return json.loads(path.read_text())
    except (OSError, ValueError):
        return None


def record_refs(records, dirs, existing):
    """The build directories the deploy records RECORDS name, following base_kit from record to record, and the
    names of their kits."""
    seen, todo, names = set(), list(records), set()
    while todo:
        p = todo.pop()
        if p in seen:
            continue
        seen.add(p)
        kit = read_json(p / "kit.json") or {}
        if kit.get("name"):
            names.add(kit["name"])
        if kit.get("base_kit"):
            todo += [q for q in dirs if q.name.endswith(kit["base_kit"]) and q not in seen]
    out = set()
    for p in seen:
        for f in p.iterdir():
            if f.is_file() and f.suffix in TEXT and f.stat().st_size < 4_000_000:
                out |= refs(f.read_text(errors="replace"), existing)
    return out, names


def kit_refs(root, existing):
    """(installed, fallback): the build directories named by the installed kit's deploy record and by the
    records of the kits in the fallback slots, each with the build directories whose kit.json names such a kit."""
    deploys = root / "private" / "deploys"
    dirs = sorted(p for p in deploys.iterdir() if p.is_dir()) if deploys.is_dir() else []
    slots = set()
    for p in reversed(dirs):  # the newest record that rotated the slots holds their list
        rotation = read_json(p / "fallbacks.json")
        if rotation is not None:
            slots = {str(v).split(" ", 2)[-1] for v in (rotation.get("after") or {}).values()}
            break
    installed, installed_names = record_refs(dirs[-1:], dirs, existing)  # the newest record is the installed kit
    fallback, fallback_names = record_refs([p for p in dirs if any(p.name.endswith(n) for n in slots if n)],
                                           dirs, existing)
    for n in existing:
        name = (read_json(root / "build" / n / "kit.json") or {}).get("name")
        if name and name in installed_names:
            installed.add(n)
        if name and name in fallback_names | slots:
            fallback.add(n)
    installs = root / "private" / "bigsurf-installs.json"
    if installs.is_file():
        installed |= refs(installs.read_text(errors="replace"), existing)
    return installed, fallback


def receipt_refs(root, existing):
    out = set()
    receipts = root / "private" / "helper-receipts"
    for f in receipts.glob("*.json") if receipts.is_dir() else ():
        receipt = read_json(f) or {}
        out |= refs(" ".join(str(receipt.get(k, "")) for k in ("script", "host_run_log")), existing)
    return out


MANIFESTS = ("kit.json", "manifest.json", "bigsurf-build.json")


def manifest_refs(root, existing, kept):
    """The build directories named by the provision manifests and by the kit manifests of the directories in
    KEPT, and of the directories those name in turn."""
    out = set()
    platform = root / "private" / "platform"
    for f in platform.glob("provision-manifest*.json") if platform.is_dir() else ():
        out |= refs(f.read_text(errors="replace"), existing)
    seen, todo = set(), list(kept | out)
    while todo:
        n = todo.pop()
        if n in seen:
            continue
        seen.add(n)
        for m in MANIFESTS:
            f = root / "build" / n / m
            if f.is_file() and f.stat().st_size < 4_000_000:
                found = refs(f.read_text(errors="replace"), existing) - {n}
                out |= found
                todo += found
    return out


def commit_text(root):
    r = subprocess.run(["git", "-C", str(root), "log", "-200", "--format=%B"], capture_output=True, text=True)
    return r.stdout


def plan(root, keep=3, now=None, commits=None):
    """Return (delete: {name: component}, kept_reason: {name: set(reasons)})."""
    now = time.time() if now is None else now
    build = root / "build"
    dirs = {p.name: p for p in build.iterdir() if p.is_dir() and not p.is_symlink()}
    existing = set(dirs)
    ids = component_ids(root)
    installed, fallback = kit_refs(root, existing)
    named = {"input": input_dirs(root, existing),
             "commit": refs(commit_text(root) if commits is None else commits, existing),
             "installed": installed, "fallback": fallback, "receipt": receipt_refs(root, existing)}
    why = {n: {reason for reason, names in named.items() if n in names} for n in dirs}
    groups = {}
    for n in dirs:
        if not n.endswith((".work", ".failed")):
            groups.setdefault(component(n, ids), []).append(n)
    for members in groups.values():
        members.sort(key=lambda n: (dirs[n].stat().st_mtime, n), reverse=True)
        for n in members[:keep]:
            why[n].add("newest")
    for n in manifest_refs(root, existing, {n for n in dirs if why[n]}):
        why[n].add("manifest")
    delete = {}
    for n, p in dirs.items():
        if why[n]:
            continue
        if n.endswith((".work", ".failed")) and now - p.stat().st_mtime < 86400:
            continue
        delete[n] = component(n, ids)
    return delete, why


def size(p):
    r = subprocess.run(["du", "-sk", str(p)], capture_output=True, text=True)
    try:
        return int(r.stdout.split()[0]) * 1024
    except (IndexError, ValueError):
        return 0


def private_sizes(root, depth=2):
    """[(bytes, path)] of the directories up to DEPTH levels under private/, from one du pass."""
    r = subprocess.run(["du", "-k", "-d", str(depth), str(root / "private")], capture_output=True, text=True)
    out = []
    for line in r.stdout.splitlines():
        kb, _, path = line.partition("\t")
        if kb.isdigit() and Path(path) != root / "private":
            out.append((int(kb) * 1024, Path(path).relative_to(root)))
    return out


def main(argv=None):
    ap = argparse.ArgumentParser(description=__doc__.split("\n")[0])
    ap.add_argument("--apply", action="store_true", help="delete (default: list what would be deleted)")
    ap.add_argument("--keep", type=int, default=3, help="newest directories kept per component (default 3)")
    ap.add_argument("--no-private-sizes", action="store_true", help="skip the private/ size listing")
    ap.add_argument("--root", type=Path, default=ROOT)
    a = ap.parse_args(argv)
    delete, why = plan(a.root, a.keep)
    groups = {}
    total = 0
    for n, c in sorted(delete.items()):
        s = size(a.root / "build" / n)
        count, t = groups.get(c, (0, 0))
        groups[c] = (count + 1, t + s)
        total += s
        print(("delete " if a.apply else "would delete ") + f"build/{n}  {s / 1e6:.0f} MB")
        if a.apply:
            shutil.rmtree(a.root / "build" / n)
    print("\ncomponent  count  size")
    for c, (count, t) in sorted(groups.items(), key=lambda x: -x[1][1]):
        print(f"{c}  {count}  {t / 1e9:.2f} GB")
    print(f"\n{'deleted' if a.apply else 'reclaimable (rerun with --apply)'}: {len(delete)} dirs, {total / 1e9:.2f} GB")
    reasons = {}
    for s in why.values():
        for reason in s:
            reasons[reason] = reasons.get(reason, 0) + 1
    print("kept: " + ", ".join(f"{n} {reason}" for reason, n in sorted(reasons.items(), key=lambda x: -x[1])))
    if not a.no_private_sizes and (a.root / "private").is_dir():
        sizes = private_sizes(a.root)
        top = sorted((s, p) for s, p in sizes if len(p.parts) == 2)
        print(f"\nprivate/ is not pruned here (each run clears its own folder: surface.py clean-run): {sum(s for s, _ in top) / 1e9:.2f} GB in directories")
        for s, p in sorted(sizes, reverse=True)[:25]:
            if s >= 1e9:
                print(f"  {s / 1e9:7.2f} GB  {p}")
    return 0


if __name__ == "__main__":
    sys.exit(main())
