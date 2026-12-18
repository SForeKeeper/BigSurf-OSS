"""The ESP record aced reads (#643 S6): /Library/Application Support/BigSurf/esp-record.json on the Surface.

  {"schema": 1, "written": ISO-8601, "installed": {"kit": NAME, "record": DEPLOY-RECORD},
   "fallbacks": [{"slot": 1..4, "label": LABEL, "kit": NAME}, ...]}

userspace/BigSurfAce/Daemon/StatusValues.swift (Value.record) parses it: schema must be 1, `written` and
`installed.kit` strings, every fallback a slot 1-4 with a string label; `installed.record` is shown when it is a
string. tools/surface.py calls update() when a read-write mount of the booted ESP ends without an error, which is
after install, restore, a fallback rotation and fallbacks setup. The content comes from the same data `surface.py
fallbacks` prints: each slot's fallback.json (label, kit) and, for the installed kit, the newest deploy record whose
config.plist is EFI/OC/config.plist byte for byte. The record is written through the password sudo path
(`sudo -S`, as install-helper does) to a temporary name and renamed into place, root:wheel 0644.

It is written only where aced is installed (its binary is executable at ACED), since aced is the only reader. A
failure never fails the operation that changed the ESP: update() returns a warning line instead of raising.
"""
import datetime
import json
import shlex

RECORD = '/Library/Application Support/BigSurf/esp-record.json'
ACED = '/Library/Application Support/BigSurf/Ace/bin/aced'   # tools/build-ace.py DAEMON_INSTALLED
SLOTS = range(1, 5)


def build(installed, slots, written=None):
    """installed: (kit name, deploy record name) of what EFI/OC holds, either None when no deploy record installed it;
    slots: {slot: fallback.json dict} as surface.py read_fallbacks() returns it ({} for an unreadable fallback.json)."""
    kit, record = installed
    return {'schema': 1,
            'written': written or datetime.datetime.now(datetime.timezone.utc).isoformat(timespec='seconds'),
            'installed': {'kit': kit or 'unrecorded (no deploy record installed EFI/OC/config.plist)',
                          'record': record},
            'fallbacks': [{'slot': n, 'label': str(slots[n].get('label') or 'unreadable fallback.json'),
                           'kit': slots[n].get('kit')} for n in sorted(slots) if n in SLOTS]}


def installed_of(deploy):
    """(kit, record name) of a deploy record directory (surface.py deploy_of), or (None, None)."""
    if deploy is None:
        return None, None
    try:
        kit = json.loads((deploy / 'kit.json').read_text())['name']
    except (OSError, ValueError, KeyError, TypeError):
        kit = None
    return kit, deploy.name


def write_command(record):
    """The root script that places RECORD atomically."""
    text = json.dumps(record, indent=1, sort_keys=True) + '\n'
    directory = RECORD.rsplit('/', 1)[0]
    tmp = f'{directory}/.esp-record.json.new'
    return (f'umask 022 && mkdir -p {shlex.quote(directory)} && printf %s {shlex.quote(text)} > {shlex.quote(tmp)} '
            f'&& chown root:wheel {shlex.quote(tmp)} && chmod 644 {shlex.quote(tmp)} '
            f'&& mv -f {shlex.quote(tmp)} {shlex.quote(RECORD)}')


def update(ssh_run, password, config_sha, read_fallbacks, deploy_of):
    """Write the record for the mounted ESP. ssh_run(command, data=None) -> CompletedProcess (surface.py ssh_run);
    password: a callable returning the access file's sudo_password; config_sha: a callable returning the sha256 of
    the mounted EFI/OC/config.plist; read_fallbacks and deploy_of as in surface.py. Returns a line to print."""
    try:
        if ssh_run(f'test -x {shlex.quote(ACED)}').returncode:
            return f'esp record: not written ({ACED} is not installed)'
        record = build(installed_of(deploy_of(config_sha())), read_fallbacks())
        secret = password()
        if not secret:
            return 'esp record: not written (no sudo_password in the access file)'
        result = ssh_run(f"sudo -S -p '' /bin/sh -c {shlex.quote(write_command(record))}",
                         data=(secret + '\n').encode())
        if result.returncode:
            err = result.stderr.decode(errors='replace').strip() if isinstance(result.stderr, bytes) else result.stderr
            return f'warning: esp record not written (rc {result.returncode}): {str(err)[-200:]}'
        return f'esp record: {RECORD} ({record["installed"]["kit"]}, {len(record["fallbacks"])} fallbacks)'
    except (SystemExit, Exception) as error:   # surface.py die() raises SystemExit; the ESP change already stands
        return f'warning: esp record not written: {error}'
