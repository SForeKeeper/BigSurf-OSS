"""Decode remote ioreg and WindowServer samples for the display and xe probes.

Each tool supplies its own FormatError through runpy so its existing handlers
catch malformed replies. Numeric conversions can also raise ValueError.
"""

import plistlib
import re

# Six readings one second apart span the five-second idle check in both tools.
CPU_SAMPLES = 6
WINDOWSERVER_CPU_COMMAND = ('pid=$(pgrep -x WindowServer | head -1); if [ -z "$pid" ]; then echo none; exit 0; fi; '
                            'echo "pid $pid"; date +%s; ps -o time= -p "$pid"; '
                            f'for i in {" ".join(str(i) for i in range(1, CPU_SAMPLES + 1))}; do ps -o %cpu= -p "$pid"; '
                            f'if [ "$i" -lt {CPU_SAMPLES} ]; then sleep 1; fi; done; ps -o time= -p "$pid"; date +%s')


def parse_ioreg_entries(data):
    """`ioreg -a ...` bytes -> list of dicts; empty output (no match) is an empty list."""
    if not data.strip():
        return []
    try:
        root = plistlib.loads(data)
    except Exception as error:  # plistlib raises several types on bad input
        raise FormatError(f'ioreg output is not a plist: {error}') from None
    if isinstance(root, dict):
        root = [root]
    if not isinstance(root, list):
        raise FormatError('ioreg plist root must be an array or dictionary')
    return [e for e in root if isinstance(e, dict)]


def parse_ps_time(text):
    """`ps -o time=` (`[[h:]m:]s.cc`) -> seconds."""
    parts = text.strip().split(':')
    if not parts or not all(re.match(r'[0-9]+(\.[0-9]+)?\Z', p) for p in parts):
        raise FormatError(f'ps time {text!r}')
    seconds = 0.0
    for part in parts:
        seconds = seconds * 60 + float(part)
    return seconds


def parse_windowserver_cpu(text):
    """Return both CPU estimates, or None if pgrep found no WindowServer."""
    lines = [l.strip() for l in text.splitlines() if l.strip()]
    if lines == ['none']:
        return None
    if len(lines) != CPU_SAMPLES + 5 or not lines[0].startswith('pid '):
        raise FormatError(f'WindowServer cpu sample has {len(lines)} lines')
    t0, t1 = int(lines[1]), int(lines[-1])
    c0, c1 = parse_ps_time(lines[2]), parse_ps_time(lines[-2])
    samples = [float(v) for v in lines[3:3 + CPU_SAMPLES]]
    # The query reports whole seconds. Equal timestamps would give a zero divisor.
    elapsed = max(t1 - t0, 1)
    return {'pid': int(lines[0][4:]), 'samples': samples, 'mean': round(sum(samples) / len(samples), 2),
            'cputime_percent': round(100.0 * (c1 - c0) / elapsed, 2), 'elapsed_s': elapsed}
