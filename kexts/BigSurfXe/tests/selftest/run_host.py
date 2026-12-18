#!/usr/bin/env python3
# SPDX-License-Identifier: MIT
"""Host harness for the BigSurfXe stage-1 shim self-test (PLAN.md X11).

    python3 -I kexts/BigSurfXe/tests/selftest/run_host.py --output <new dir>

Builds glue/selftest's host-runnable cases against shim code compiled on the host (tests/selftest/README.md)
and runs these variants, each under the sanitizer named:

  forked-tsan / forked-asan     linux_schedule.c, linux_rcu.c and nmx_task.c from a fork-xe.py work copy: all
                                pass, and no unlock report of linux_rcu.c is printed while pinned
  sched-control-tsan            pristine linux_schedule.c (no E-LKPI-1): sched-window-woken must fail
  rcu-control-asan              linux_rcu.c with FreeBSD's unlock record lookup (pre NullMoth-Xe 0040):
                                rcu-srcu-migrate must fail
  taskq-control-tsan            nmx_task.c without E-NMX-TQBUSY: taskq-drain-busy must fail
  rcupr-control-asan            linux_rcu.c without E-NMX-RCUPR: every case passes, and the migration report
                                is printed while pinned (interrupts off on NullMoth)
  suites.json entries           exactly as tools/test-gpu-xe.py host compiles them
  kobject-forked-asan           host/kobject/kobject_unwind.c over the work copy's linux_kobject.c and linux/sysfs.h
                                (A57: E-LKPI-KOBJ-REF, E-LKPI-SYSFS-OID): xe's engines tree unwound in devm order,
                                each oid freed once; kobject-control-asan (pristine text) must fail engines-unwind
                                and add-fail only

plus: a fidelity check that the real header lines the host fake mirrors still read that way; an include audit
of the kenv units (which vendored headers they really used); a source audit for the power-on-as-resume class
(no PM driver in glue/xnu); every emitted record parsed with tools/test-gpu-xe.py's v1 parser; and the subtest
inventory (host+device / device-only). Writes report.json and summary.txt into --output; exit 0 when all pass.
Nothing from refs/ is read or run. The repository tree is not modified (checked).
"""
import argparse
import hashlib
import json
import os
import re
import runpy
import shutil
import subprocess
import sys
from pathlib import Path

HERE = Path(__file__).resolve().parent
KEXT = HERE.parents[1]
ROOT = KEXT.parents[1]
HOST = HERE / 'host'
REL = lambda p: str(Path(p).resolve().relative_to(ROOT))  # noqa: E731

SCHED = 'vendor/freebsd-src/sys/compat/linuxkpi/common/src/linux_schedule.c'
RCU = 'shim/nullmoth/override/src/linux_rcu.c'
TASK = 'shim/nullmoth/bsdcompat/src/nmx_task.c'
KOBJ = 'vendor/freebsd-src/sys/compat/linuxkpi/common/src/linux_kobject.c'
LKPI_INC_REL = 'vendor/freebsd-src/sys/compat/linuxkpi/common/include'
KOBJ_TEST = HOST / 'kobject/kobject_unwind.c'
KOBJ_CONTROL_FAILS = {'engines-unwind', 'add-fail'}
LKPI_INC = KEXT / 'vendor/freebsd-src/sys/compat/linuxkpi/common/include'
LKPI_SRC = KEXT / 'vendor/freebsd-src/sys/compat/linuxkpi/common/src'
BSD_INC = KEXT / 'shim/nullmoth/bsdcompat/include'

C_SOURCES = ['kenv_st_runner.c', 'kenv_st_pm.c', 'kenv_st_sched.c', 'kenv_st_rcu.c', 'kenv_st_taskq.c', 'kenv_st_g2h.c',
             'kenv_linux_schedule.c', 'kenv_nmx_sleep.c', 'kenv_nmx_task.c', 'kenv_linux_rcu.c', 'kenv_ck_epoch.c',
             'hostkpi_k.c', 'host_os.c', 'bsxe_port_host.c']
CXX_SOURCES = [HOST / 'bsxe_st_host_main.cpp', KEXT / 'glue/core/LogLine.cpp']
BASE_FLAGS = ['-Wall', '-Wextra', '-Werror', '-g']
KENV_FLAGS = ['-I' + REL(HOST / 'kinclude'), '-idirafter', REL(BSD_INC), '-DCK_USE_CC_BUILTINS=1',
              '-Wno-unused-parameter', '-Wno-sign-compare', '-Wno-pointer-sign']
# Vendored headers a kenv unit may really include (everything else must come from kinclude/ or the SDK).
ALLOWED_VENDOR_HEADERS = [re.compile(p) for p in (
    r'vendor/freebsd-src/sys/compat/linuxkpi/common/include/linux/(rcupdate|srcu|pm_runtime)\.h$',
    r'shim/nullmoth/bsdcompat/include/machine/atomic\.h$',
    r'shim/nullmoth/bsdcompat/include/(gcc/(aarch64/)?)?ck_[a-z_]+\.h$',
)]

# The real header lines whose behaviour the fake (tests/selftest/host/kinclude/hostkpi.h) copies.
FIDELITY = [
    (LKPI_INC / 'linux/sched.h', r'#define\s+TASK_UNINTERRUPTIBLE\s+0x0002'),
    (LKPI_INC / 'linux/sched.h', r'#define\s+TASK_NORMAL\s+\(TASK_INTERRUPTIBLE \| TASK_UNINTERRUPTIBLE\)'),
    (LKPI_INC / 'linux/sched.h', r'#define\s+TASK_WAKING\s+0x0100'),
    (LKPI_INC / 'linux/sched.h', r'#define\s+set_task_state\(task, x\)\s+atomic_set\(&\(task\)->state, \(x\)\)'),
    (LKPI_INC / 'linux/sched.h', r'#define\s+set_current_state\(x\)\s+set_task_state\(current, x\)'),
    (LKPI_INC / 'linux/sched.h', r'#define\s+schedule_timeout\(timeout\)\s*\\\s*linux_schedule_timeout\(timeout\)'),
    (LKPI_INC / 'linux/wait.h', r'#define WQ_FLAG_WOKEN\s+0x02'),
    (LKPI_INC / 'linux/wait.h', r'#define\s+wake_up\(wqh\)\s*\\\s*linux_wake_up\(wqh, TASK_NORMAL, 1, false\)'),
    (LKPI_INC / 'linux/wait.h', r'#define\s+DEFINE_WAIT\(name\)\s*\\\s*DEFINE_WAIT_FUNC\(name, autoremove_wake_function\)'),
    (LKPI_INC / 'linux/wait.h', r'\.private = current,\s*\\\s*\.func = function,'),
    (LKPI_INC / 'linux/wait.h', r'#define\s+wait_woken\(wq, state, timeout\)\s*\\\s*linux_wait_woken\(\(wq\), \(state\), \(timeout\)\)'),
    (LKPI_INC / 'linux/wait.h', r'#define\s+prepare_to_wait\(wqh, wq, state\)\s+linux_prepare_to_wait\(wqh, wq, state\)'),
    (LKPI_INC / 'linux/wait.h', r'add_wait_queue\(wait_queue_head_t \*wqh, wait_queue_t \*wq\)\s*\{\s*spin_lock\(&wqh->lock\);\s*__add_wait_queue\(wqh, wq\);'),
    (LKPI_INC / 'linux/wait.h', r'list_add\(&wq->task_list, &wqh->task_list\);'),
    # #109 g2h-fence-wait: hostkpi.h copies __wait_event_common and wait_event_timeout
    (LKPI_INC / 'linux/wait.h', r'#define\s+__wait_event_common\(wqh, cond, timeout, state, lock\) \(\{\s*\\\s*DEFINE_WAIT\(__wq\);\s*\\\s*const long __timeout = \(\(long\)\(timeout\)\) < 1 \? 1 : \(timeout\);\s*\\\s*long __start = jiffies;'),
    (LKPI_INC / 'linux/wait.h', r'__ret = linux_wait_event_common\(&\(wqh\), &__wq,\s*\\\s*__timeout, state, lock\);'),
    (LKPI_INC / 'linux/wait.h', r'if \(__ret == -EWOULDBLOCK\)\s*\\\s*__ret = !!\(cond\);\s*\\\s*else if \(__ret != -ERESTARTSYS\) \{\s*\\\s*__ret = __timeout \+ __start - jiffies;'),
    (LKPI_INC / 'linux/wait.h', r'#define\s+wait_event_timeout\(wqh, cond, timeout\) \(\{\s*\\\s*__wait_event_common\(wqh, cond, timeout, TASK_UNINTERRUPTIBLE,\s*\\\s*NULL\);\s*\\\s*\}\)'),
    (LKPI_INC / 'linux/spinlock.h', r'typedef struct mtx spinlock_t;'),
    (LKPI_INC / 'linux/types.h', r'struct rcu_head \{\s*void \*raw\[2\];'),
    (KEXT / 'shim/nullmoth/override/include/linux/jiffies.h', r'msecs_to_jiffies\(uint64_t msec\)'),
    (BSD_INC / 'sys/kernel.h', r'#define ticks nmx_ticks\(\)'),
    (BSD_INC / 'sys/sleepqueue.h', r'#define sleepq_set_timeout\(wchan, timo\) sleepq_set_timeout_sbt\(\(wchan\), tick_sbt \* \(timo\), 0, C_HARDCLOCK\)'),
    (BSD_INC / 'sys/sleepqueue.h', r'#define SLEEPQ_INTERRUPTIBLE 0x100'),
    (BSD_INC / 'sys/condvar.h', r'#define cv_wait\(cvp, lock\) _cv_wait\(\(cvp\), &\(lock\)->lock_object\)'),
    (BSD_INC / 'sys/pcpu.h', r'#define curcpu nmx_curcpu\(\)'),
    (BSD_INC / 'sys/pcpu.h', r'#define DPCPU_GET\(n\) \(nmx_dpcpu_##n\[curcpu\]\)'),
    (BSD_INC / 'sys/pcpu.h', r'#define DPCPU_ID_GET\(i, n\) \(nmx_dpcpu_##n\[\(i\)\]\)'),
    (BSD_INC / 'sys/sched.h', r'#define critical_enter\(\) nmx_critical_enter\(\)'),
    (BSD_INC / 'sys/time.h', r'#define SBT_1MS \(SBT_1S / 1000\)'),
    (BSD_INC / 'sys/callout.h', r'#define C_ABSOLUTE 0x0400'),
    (KEXT / 'shim/nullmoth/bsdcompat/src/nmx_kernel.c', r'void sched_pin\(void\)\s*\{\s*nmx_critical_enter\(\);'),
    (KEXT / 'shim/nullmoth/bsdcompat/src/nmx_kernel.c', r'void sched_bind\(struct thread \*td, int cpu\) \{ \}'),
    (KEXT / 'shim/nullmoth/bsdcompat/src/nmx_port.c', r'STEP\(nmx_sleepq_init\(\)\);'),
    # nmx_task.c: the struct task layout, msleep/wakeup and the LinuxKPI callers the taskqueue cases stand for
    (BSD_INC / 'sys/_task.h', r'struct task \{\s*STAILQ_ENTRY\(task\) ta_link;\s*uint16_t ta_pending;\s*uint8_t ta_priority;\s*uint8_t ta_flags;'),
    (BSD_INC / 'sys/_task.h', r'#define TASK_ENQUEUED 0x1'),
    (BSD_INC / 'sys/taskqueue.h', r'#define TASK_INIT\(t, p, f, c\) TASK_INIT_FLAGS\(t, p, f, c, 0\)'),
    (BSD_INC / 'sys/mutex.h', r'#define msleep\(chan, mtx, pri, wmesg, timo\) nmx_sleep\(\(chan\), \(\(mtx\) \? &\(mtx\)->lock_object : NULL\), \(pri\), \(wmesg\), \(timo\)\)'),
    (BSD_INC / 'sys/proc.h', r'#define wakeup\(chan\) nmx_wakeup\(chan\)'),
    (BSD_INC / 'sys/proc.h', r'#define wakeup_one\(chan\) nmx_wakeup_one\(chan\)'),
    (LKPI_SRC / 'linux_work.c', r'case WORK_ST_EXEC:\s*tq = work->work_queue->taskqueue;\s*if \(taskqueue_cancel\(tq, &work->work_task, NULL\) != 0\)\s*taskqueue_drain\(tq, &work->work_task\);'),
    (LKPI_SRC / 'linux_work.c', r'retval = taskqueue_poll_is_busy\(tq, &work->work_task\);\s*taskqueue_drain\(tq, &work->work_task\);'),
    (LKPI_SRC / 'linux_work.c', r'linux_irq_work_tq = taskqueue_create_fast\("linuxkpi_irq_wq",\s*M_WAITOK, taskqueue_thread_enqueue, &linux_irq_work_tq\);\s*taskqueue_start_threads\(&linux_irq_work_tq, 1, PWAIT,'),
    # the kobject test's sysctl fake (host/kobject/stubs/kobj_env.h): recursive remove, then free (A57)
    (KEXT / 'shim/nullmoth/bsdcompat/src/nmx_sysctl.c', r'while \(\(c = SLIST_FIRST\(&o->oid_children\)\) != NULL\) \{\s*SLIST_REMOVE_HEAD\(&o->oid_children, oid_link\);\s*c->oid_parent = NULL;\s*\(void\)remove_locked\(c, del, recurse\);'),
    (KEXT / 'shim/nullmoth/bsdcompat/src/nmx_sysctl.c', r'if \(del\)\s*oid_free\(o\);'),
    (LKPI_INC / 'linux/sysfs.h', r'oid = SYSCTL_ADD_NODE\(NULL, SYSCTL_CHILDREN\(kobj->parent->oidp\),'),
    # console output with interrupts off (E-NMX-RCUPR): critical_enter, hence sched_pin, disables interrupts
    (KEXT / 'shim/nullmoth/bsdcompat/src/nmx_kernel.c', r'boolean_t was = ml_set_interrupts_enabled\(FALSE\);'),
]

RCU_CONTROL = ('record = &DPCPU_ID_GET(cpu1 - 1, linux_epoch_record[type]);',
               'record = &DPCPU_GET(linux_epoch_record[type]); /* negative control: FreeBSD\'s unlock record */')
# linux_rcu.c's two unlock reports (E-NMX-RCUPR moves both after sched_unpin); printf format prefixes
RCUPR_FORMATS = ('NullMoth xkpi: RCU(%u) reader tid %d ', 'NullMoth xkpi: rcu_read_unlock(%u) with no record ')
RCU_MIGRATION_FORMAT = RCUPR_FORMATS[0]
PM_AUDIT = re.compile(r'\b(registerPowerDriver|joinPMtree|addPowerChild|nmx_port_power)\s*\(')
# #683 H2.2 (f9ec741f): behind bigsurf-s4=1, BigSurfXe::pmJoin joins the PM tree and registers the power driver;
# its setPowerState forwards a power-on only after a suspend (NullMoth-Xe 0031's rule, which pm-first-on checks at
# run time). Those two calls are allowed there, and only while that guard stands; nmx_port_power stays refused.
PM_JOIN = ('service/BigSurfXe.cpp', re.compile(r'^void BigSurfXe::pmJoin\(IOPCIDevice \*gfx\) \{$'),
           re.compile(r'if \(!suspended\) return kIOPMAckImplied;'))


def run(argv, cwd, env, timeout, log):
    try:
        p = subprocess.run([str(a) for a in argv], cwd=str(cwd), env=env, capture_output=True, text=True,
                           timeout=timeout)
        code, out, err = p.returncode, p.stdout, p.stderr
    except subprocess.TimeoutExpired as e:
        code, out, err = None, e.stdout or '', e.stderr or ''
        out = out.decode() if isinstance(out, bytes) else out
        err = err.decode() if isinstance(err, bytes) else err
    log.write_text(f'$ {" ".join(str(a) for a in argv)}\nexit {code}\n--- stdout\n{out}\n--- stderr\n{err}\n')
    return code, out


def snapshot():
    h = {}
    # this harness's inputs only (other chunks edit their own files under kexts/BigSurfXe concurrently)
    for part in ('glue/selftest', 'glue/core', 'tests/selftest', 'vendor', 'shim', 'fork_edits.py'):
        base = KEXT / part
        files = [base] if base.is_file() else sorted(p for p in base.rglob('*') if p.is_file())
        for f in files:
            h[REL(f)] = hashlib.sha256(f.read_bytes()).hexdigest()
    return h


def build_and_run(name, out, env, sanitize, extra, expect_fail, log_dir, cwd_files=None):
    where = log_dir / name
    where.mkdir()
    san = ['-fsanitize=' + sanitize, '-fno-sanitize-recover=all']
    objs, deps = [], []
    defines = list(extra) + [f'-DBSXE_ST_SUITE="{name}"']
    if expect_fail:
        defines.append(f'-DBSXE_ST_EXPECT_FAIL="{expect_fail}"')
    sources = [(HOST / s, ['xcrun', 'clang', '-std=gnu11']) for s in C_SOURCES]
    sources += [(s, ['xcrun', 'clang++', '-std=c++17']) for s in CXX_SOURCES]
    for i, (src, cc) in enumerate(sources):
        obj = where / f'{i:02d}-{src.name}.o'
        dep = obj.with_suffix('.d')
        code, _ = run(cc + BASE_FLAGS + san + KENV_FLAGS + defines + ['-MD', '-MF', dep, '-c', REL(src), '-o', obj],
                      ROOT, env, 600, where / f'cc-{src.name}.log')
        if code != 0:
            return {'variant': name, 'pass': False, 'details': f'compile of {src.name} exit {code}'}
        objs.append(obj)
        deps.append(dep)
    binary = where / 'selftest'
    code, _ = run(['xcrun', 'clang++'] + san + objs + ['-o', binary], ROOT, env, 600, where / 'link.log')
    if code != 0:
        return {'variant': name, 'pass': False, 'details': f'link exit {code}'}
    code, stdout = run([binary], where, env, 300, where / 'run.log')
    try:
        result = json.loads(stdout)
    except ValueError:
        return {'variant': name, 'pass': False, 'details': f'run exit {code}, no JSON'}
    return {'variant': name, 'pass': code == 0 and result.get('FAIL') == 0, 'exit': code, 'sanitize': sanitize,
            'expect_fail': expect_fail, 'result': result, 'depfiles': [str(d) for d in deps]}


def include_audit(depfiles):
    """Vendored headers the kenv units really included, and any that are not on the allow list."""
    used, bad = set(), set()
    for d in depfiles:
        text = Path(d).read_text().replace('\\\n', ' ')
        for tok in text.split(':', 1)[-1].split():
            p = Path(tok)
            if not p.is_absolute():
                p = ROOT / p
            try:
                rel = str(p.resolve().relative_to(KEXT))
            except ValueError:
                continue
            if not rel.endswith('.h') or not (rel.startswith('vendor/') or rel.startswith('shim/')):
                continue
            used.add(rel)
            if not any(r.search(rel) for r in ALLOWED_VENDOR_HEADERS):
                bad.add(rel)
    return {'check': 'X11-INCLUDES', 'pass': not bad, 'details': {'vendored_headers_used': sorted(used),
                                                                   'unexpected': sorted(bad)}}


def fidelity():
    rows = []
    for path, pattern in FIDELITY:
        ok = path.is_file() and re.search(pattern, path.read_text(errors='replace')) is not None
        rows.append({'header': REL(path), 'pattern': pattern, 'pass': ok})
    return {'check': 'X11-FIDELITY', 'pass': all(r['pass'] for r in rows), 'details': rows}


def pm_audit():
    hits = []
    xnu = KEXT / 'glue/xnu'
    for f in sorted(xnu.rglob('*')) if xnu.is_dir() else []:
        if f.suffix in ('.cpp', '.c', '.hpp', '.h'):
            text = f.read_text(errors='replace')
            join = f == xnu / PM_JOIN[0] and PM_JOIN[2].search(text) is not None
            inside = False
            for n, line in enumerate(text.splitlines(), 1):
                inside = (inside or (join and PM_JOIN[1].match(line) is not None)) and line != '}'
                match = PM_AUDIT.search(line)
                if match and not (inside and match.group(1) != 'nmx_port_power'):
                    hits.append(f'{REL(f)}:{n}: {line.strip()}')
    return {'check': 'X11-PM-FIRST-ON-AUDIT', 'pass': not hits,
            'details': {'scanned': REL(xnu), 'calls': hits,
                        'rule': 'glue-plan.md 6.3: PM join calls only in the S4/S0ix opt-in '
                                'BigSurfXe::pmJoin (#683), whose setPowerState forwards a power-on only after a '
                                'suspend; nothing forwards a power-on to nmx_port_power (NullMoth-Xe 0031)'}}


def parse_lines(variants):
    tool = runpy.run_path(str(ROOT / 'tools/test-gpu-xe.py'), run_name='x11_selftest_parse')
    parse, bad, n = tool['parse_log_line'], [], 0
    for v in variants:
        for r in (v.get('result') or {}).get('records', []):
            n += 1
            try:
                ev = parse(r['line'])
                if ev is None or ev.get('ev') != 'step':
                    bad.append(r['line'])
            except Exception as e:  # FormatError
                bad.append(f'{r["line"]}: {e}')
    return {'check': 'X11-V1-PARSE', 'pass': n > 0 and not bad, 'details': {'lines': n, 'rejected': bad}}


def suites_json(env, log_dir):
    """Every tests/selftest/suites.json entry, compiled the way tools/test-gpu-xe.py host does."""
    rows = []
    for suite in json.loads((HERE / 'suites.json').read_text()):
        where = log_dir / ('suite-' + suite['name'])
        where.mkdir()
        san = ['-fsanitize=' + suite.get('sanitize', 'address,undefined'), '-fno-sanitize-recover=all']
        objs, ok, detail = [], True, ''
        for i, s in enumerate(suite['sources']):
            src = (KEXT / s) if (KEXT / s).is_file() else (HERE / s)
            cc = ['xcrun', 'clang', '-std=gnu11'] if src.suffix == '.c' else ['xcrun', 'clang++', '-std=c++17']
            obj = where / f'{i}.o'
            code, _ = run(cc + BASE_FLAGS + san + suite['flags'] + ['-c', src, '-o', obj], ROOT, env, 600,
                          where / f'cc{i}.log')
            if code != 0:
                ok, detail = False, f'compile {s} exit {code}'
                break
            objs.append(obj)
        if ok:
            code, _ = run(['xcrun', 'clang++'] + san + objs + ['-o', where / 'bin'], ROOT, env, 600,
                          where / 'link.log')
            ok = code == 0
            detail = f'link exit {code}'
        if ok:
            code, out = run([where / 'bin'], where, env, 300, where / 'run.log')
            try:
                counts = json.loads(out)
            except ValueError:
                counts = {}
            ok = code == 0 and counts.get('FAIL') == 0
            detail = {'exit': code, 'PASS': counts.get('PASS'), 'FAIL': counts.get('FAIL')}
        rows.append({'check': f'HOST-SUITE:selftest/{suite["name"]}', 'pass': ok, 'details': detail})
    return rows


def kobject_unwind(root, name, env, log_dir, expect_fail):
    """host/kobject/kobject_unwind.c over linux_kobject.c and linux/sysfs.h under `root` (A57)."""
    where = log_dir / name
    where.mkdir()
    binary = where / 'bin'
    code, _ = run(['xcrun', 'clang', '-std=gnu11'] + BASE_FLAGS +
                  ['-fsanitize=address,undefined', '-fno-sanitize-recover=all', '-Wno-unused-parameter',
                   '-Wno-sign-compare', '-I' + REL(HOST / 'kobject/stubs'), '-idirafter', str(root / LKPI_INC_REL),
                   f'-DBSXE_KOBJ_SRC="{root / KOBJ}"', REL(KOBJ_TEST), '-o', binary], ROOT, env, 600,
                  where / 'cc.log')
    if code != 0:
        return {'check': f'X11-VARIANT:{name}', 'pass': False, 'details': f'compile exit {code}'}
    code, out = run([binary], where, env, 300, where / 'run.log')
    try:
        result = json.loads(out)
    except ValueError:
        return {'check': f'X11-VARIANT:{name}', 'pass': False, 'details': f'run exit {code}, no JSON'}
    failed = {k for k, v in result.get('cases', {}).items() if v != 'pass'}
    ok = (code == 0 and result.get('FAIL') == 0) if not expect_fail else (code == 1 and failed == expect_fail)
    return {'check': f'X11-VARIANT:{name}', 'pass': ok,
            'details': {'exit': code, 'cases': result.get('cases'), 'expect_fail': sorted(expect_fail)}}


def unapply(text, edit_id):
    """text with fork edit `edit_id` undone (rows in reverse order), and whether every row was found once."""
    fx = runpy.run_path(str(ROOT / 'tools/fork-xe.py'), run_name='x11_selftest_fork')
    rows = [e for e in fx['load'](KEXT / 'fork_edits.py') if e.id == edit_id]
    ok = bool(rows)
    for e in reversed(rows):
        ok = ok and text.count(e.new) == e.count
        text = text.replace(e.new, e.old)
    return text, ok


def console_check(v, pinned_expected):
    """E-NMX-RCUPR: the unlock reports and how many ran pinned (interrupts off on NullMoth)."""
    rows = [c for c in (v.get('result') or {}).get('console', []) if c['fmt'].startswith(RCUPR_FORMATS)]
    pinned = sum(c['irqoff'] for c in rows)
    migrations = sum(c['n'] for c in rows if c['fmt'].startswith(RCU_MIGRATION_FORMAT))
    others = [c for c in (v.get('result') or {}).get('console', []) if c['irqoff'] and c not in rows]
    ok = v.get('result') is not None and migrations > 0 and ((pinned > 0) if pinned_expected else (pinned == 0))
    return {'check': f'X11-CONSOLE-PINNED:{v["variant"]}', 'pass': ok,
            'details': {'expect': 'printed while pinned' if pinned_expected else 'none printed while pinned',
                        'unlock_reports': rows, 'migration_reports': migrations, 'pinned': pinned,
                        'other_formats_printed_while_pinned': others}}


def main(argv=None):
    ap = argparse.ArgumentParser(description=__doc__.split('\n')[0])
    ap.add_argument('--output', type=Path, required=True, help='new directory for evidence')
    args = ap.parse_args(argv)
    if args.output.exists():
        raise SystemExit(f'output must not exist: {args.output}')
    out = args.output.resolve()
    out.mkdir(parents=True)
    tmp = out / 'tmp'
    tmp.mkdir()
    env = {k: v for k, v in os.environ.items() if k != 'SDKROOT'}
    env.update(TMPDIR=str(tmp), ASAN_OPTIONS='detect_leaks=0', UBSAN_OPTIONS='halt_on_error=1:print_stacktrace=1',
               TSAN_OPTIONS='halt_on_error=1')
    before = snapshot()

    # Fork-edited work copy (E-LKPI-1 in linux_schedule.c, E-NMX-41/E-NMX-RCUPR in linux_rcu.c, E-NMX-TQEXIT/
    # E-NMX-TQBUSY in nmx_task.c), as the build makes it.
    work = out / 'work'
    for part in ('vendor', 'shim'):
        shutil.copytree(KEXT / part, work / part, symlinks=True)
    code, fork_out = run([sys.executable, '-I', ROOT / 'tools/fork-xe.py', 'apply', '--work', work], ROOT, env, 600,
                         out / 'fork-apply.log')
    checks = [{'check': 'X11-FORK-APPLY', 'pass': code == 0, 'details': {'exit': code}}]
    sched_fork, rcu_fork, task_fork = work / SCHED, work / RCU, work / TASK
    control = out / 'control'
    control.mkdir()
    rcu_ctl = control / 'linux_rcu_pre0040.c'
    text = rcu_fork.read_text() if rcu_fork.is_file() else ''
    checks.append({'check': 'X11-RCU-CONTROL-MUTATION', 'pass': text.count(RCU_CONTROL[0]) == 1,
                   'details': {'anchor': RCU_CONTROL[0], 'count': text.count(RCU_CONTROL[0])}})
    rcu_ctl.write_text(text.replace(RCU_CONTROL[0], RCU_CONTROL[1]))
    # the two shim fixes' controls: the work copy with only that fork edit undone
    task_ctl, rcupr_ctl = control / 'nmx_task_no_tqbusy.c', control / 'linux_rcu_no_rcupr.c'
    for name, src, dst, eid in (('TASKQ', task_fork, task_ctl, 'E-NMX-TQBUSY'),
                                ('RCUPR', rcu_fork, rcupr_ctl, 'E-NMX-RCUPR')):
        undone, ok = unapply(src.read_text() if src.is_file() else '', eid)
        checks.append({'check': f'X11-{name}-CONTROL-MUTATION', 'pass': ok, 'details': {'undone': eid}})
        dst.write_text(undone)

    fork_defs = [f'-DBSXE_SCHED_SRC="{sched_fork}"', f'-DBSXE_RCU_SRC="{rcu_fork}"', f'-DBSXE_TASK_SRC="{task_fork}"']
    variants = []
    builds = out / 'builds'
    builds.mkdir()
    if checks[0]['pass']:
        variants.append(build_and_run('forked-tsan', out, env, 'thread', fork_defs, '', builds))
        variants.append(build_and_run('forked-asan', out, env, 'address,undefined', fork_defs, '', builds))
        variants.append(build_and_run('rcu-control-asan', out, env, 'address,undefined',
                                      [f'-DBSXE_SCHED_SRC="{sched_fork}"', f'-DBSXE_RCU_SRC="{rcu_ctl}"',
                                       f'-DBSXE_TASK_SRC="{task_fork}"'], 'rcu-srcu-migrate', builds))
        variants.append(build_and_run('taskq-control-tsan', out, env, 'thread',
                                      [f'-DBSXE_SCHED_SRC="{sched_fork}"', f'-DBSXE_RCU_SRC="{rcu_fork}"',
                                       f'-DBSXE_TASK_SRC="{task_ctl}"'], 'taskq-drain-busy', builds))
        variants.append(build_and_run('rcupr-control-asan', out, env, 'address,undefined',
                                      [f'-DBSXE_SCHED_SRC="{sched_fork}"', f'-DBSXE_RCU_SRC="{rcupr_ctl}"',
                                       f'-DBSXE_TASK_SRC="{task_fork}"'], '', builds))
    variants.append(build_and_run('sched-control-tsan', out, env, 'thread',
                                  [f'-DBSXE_RCU_SRC="{rcu_fork}"', f'-DBSXE_TASK_SRC="{task_fork}"'],
                                  'sched-window-woken', builds))
    for v in variants:
        checks.append({'check': f'X11-VARIANT:{v["variant"]}', 'pass': v['pass'],
                       'details': {k: v.get(k) for k in ('exit', 'sanitize', 'expect_fail', 'details')}
                       | {'counts': {k: (v.get('result') or {}).get(k) for k in ('PASS', 'FAIL', 'stage_rc')}}})
    by_name = {v['variant']: v for v in variants}
    for name, pinned in (('forked-tsan', False), ('forked-asan', False), ('rcupr-control-asan', True)):
        if name in by_name:
            checks.append(console_check(by_name[name], pinned))
        else:
            checks.append({'check': f'X11-CONSOLE-PINNED:{name}', 'pass': False, 'details': 'variant not built'})
    if checks[0]['pass']:
        checks.append(kobject_unwind(work, 'kobject-forked-asan', env, builds, set()))
    checks.append(kobject_unwind(KEXT, 'kobject-control-asan', env, builds, KOBJ_CONTROL_FAILS))
    checks.append(include_audit([d for v in variants for d in v.get('depfiles', [])]))
    checks.append(fidelity())
    checks.append(pm_audit())
    checks.append(parse_lines(variants))
    checks += suites_json(env, builds)

    after = snapshot()
    changed = sorted(k for k in set(before) | set(after) if before.get(k) != after.get(k))
    checks.append({'check': 'X11-TREE-UNCHANGED', 'pass': not changed, 'details': changed})

    inventory = []
    ref = next((v['result'] for v in variants if v['variant'] == 'forked-asan' and v.get('result')), None)
    for r in (ref or {}).get('records', []):
        inventory.append({k: r[k] for k in ('name', 'class', 'where', 'required')} |
                         {'host_outcome': r['outcome'], 'host_rc': r['rc']})
    ok = all(c['pass'] for c in checks)
    report = {'passed': ok, 'hardware_qualified': False, 'checks': checks, 'inventory': inventory,
              'variants': [{k: v.get(k) for k in ('variant', 'pass', 'exit', 'sanitize', 'expect_fail')} |
                           {'records': [{k: r[k] for k in ('name', 'rc', 'outcome', 'ms')}
                                        for r in (v.get('result') or {}).get('records', [])]}
                           for v in variants],
              'limitations': ['Device-only subtests are compiled only into the kext and run in stage 1 on the '
                              'Surface; see tests/selftest/README.md for why each cannot run here.']}
    (out / 'report.json').write_text(json.dumps(report, indent=2, default=str) + '\n')
    lines = [f'BigSurfXe X11 self-test host run {out}', f'passed={ok} hardware_qualified=false', '', 'Checks:']
    lines += [f'  {"pass" if c["pass"] else "FAIL":4} {c["check"]}' for c in checks]
    lines += ['', 'Variants (host-runnable subtests; rc 1 pass, negative = failure code):']
    for v in variants:
        recs = [r for r in (v.get('result') or {}).get('records', []) if r['where'] != 'device']
        lines.append(f'  {v["variant"]:20} {"pass" if v["pass"] else "FAIL"}  ' +
                     ' '.join(f'{r["name"]}={r["rc"]}' for r in recs))
    lines += ['', 'Subtest inventory:', f'  {"name":26} {"class":16} {"where":12} req host-result']
    lines += [f'  {i["name"]:26} {i["class"]:16} {i["where"]:12} {i["required"]:3} {i["host_outcome"]}'
              for i in inventory]
    (out / 'summary.txt').write_text('\n'.join(lines) + '\n')
    print('\n'.join(lines))
    shutil.rmtree(work)
    return 0 if ok else 1


if __name__ == '__main__':
    raise SystemExit(main())
