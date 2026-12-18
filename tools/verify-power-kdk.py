#!/usr/bin/env python3
"""Check exact RELEASE DWARF UUID and every ABI-102 PM field against captured KC.

Uses dwarfdump only: never loads KDK Python/LLDB scripts or executes reference code.
"""
import argparse
import json
import re
import runpy
import subprocess
from pathlib import Path

ROOT = Path(__file__).resolve().parent.parent
DISPATCH = 'pmCPUStateInit cstateInit MachineIdle GetDeadline SetDeadline Deadline exitIdle markCPURunning pmCPUControl pmCPUHalt getMaxSnoop setMaxBusDelay getMaxBusDelay setMaxIntDelay getMaxIntDelay pmCPUSafeMode pmTimerStateSave pmTimerStateRestore exitHalt exitHaltToOff markAllCPUsOff pmSetRunCount pmIsCPUUnAvailable pmChooseCPU pmIPIHandler pmThreadTellUrgency pmActiveRTThreads pmInterruptPrewakeApplicable pmThreadGoingOffCore'.split()
CALLBACKS = 'setRTCPop resyncDeadlines initComplete GetLCPU GetCore GetDie GetPackage GetMyLCPU GetMyCore GetMyDie GetMyPackage GetPkgRoot LockCPUTopology GetHibernate LCPUtoProcessor ThreadBind GetSavedRunCount pmSendIPI GetNanotimeInfo ThreadGetUrgency timerQueueMigrate RTCClockAdjust topoParms InterruptPending IsInterrupting InterruptStats DisableApicTimer'.split()

SIGNATURES = {
    'MachineIdle': 'uint64_t (*)(uint64_t)',
    'GetDeadline': 'uint64_t (*)(x86_lcpu_t *)',
    'SetDeadline': 'uint64_t (*)(x86_lcpu_t *, uint64_t)',
    'Deadline': 'void (*)(x86_lcpu_t *)',
    'exitIdle': 'boolean_t (*)(x86_lcpu_t *)',
    'pmIPIHandler': 'int (*)(void *)',
    'ThreadBind': 'processor_t (*)(processor_t)',
    'LCPUtoProcessor': 'processor_t (*)(int)',
    'InterruptPending': 'boolean_t (*)()',
    'setRTCPop': 'uint64_t (*)(uint64_t)',
    'resyncDeadlines': 'void (*)(int)',
}

def dump(dwarf, *args):
    return subprocess.check_output(['/usr/bin/xcrun', 'dwarfdump', *args, str(dwarf)], text=True)

def parse_layout(text):
    size = re.search(r'DW_AT_byte_size\s*\((0x[0-9a-fA-F]+|[0-9]+)\)', text)
    if not size:
        raise ValueError('missing DWARF structure size')
    fields = []
    for member in text.split('DW_TAG_member')[1:]:
        name = re.search(r'DW_AT_name\s*\("([^"]+)"\)', member)
        offset = re.search(r'DW_AT_data_member_location\s*\((0x[0-9a-fA-F]+|[0-9]+)\)', member)
        if not name or not offset:
            raise ValueError('incomplete DWARF member')
        if name[1] in SIGNATURES:
            signature = re.search(r'DW_AT_type\s*\(0x[0-9a-fA-F]+ "([^"]+)"\)', member)
            if not signature or signature[1] != SIGNATURES[name[1]]:
                raise ValueError('ABI-102 signature mismatch '+name[1])
        fields.append((name[1], int(offset[1], 0)))
    return int(size[1], 0), fields

def verify_layout(text, names):
    size, fields = parse_layout(text)
    if size != len(names)*8 or fields != [(name, i*8) for i, name in enumerate(names)]:
        raise ValueError('ABI-102 PM type layout mismatch')

PIN_FUNCTIONS = {
    'port_name_to_thread': ('thread_t', ['mach_port_name_t', 'port_intrans_options_t']),
    'thread_deallocate': ('void', ['thread_t']), 'thread_tid': ('uint64_t', ['thread_t']),
    'get_threadtask': ('task_t', ['thread_t']),
    'thread_mtx_lock': ('void', ['thread_t']), 'thread_mtx_unlock': ('void', ['thread_t']),
    'thread_hold': ('void', ['thread_t']), 'thread_release': ('void', ['thread_t']),
    'thread_stop': ('boolean_t', ['thread_t', 'boolean_t']), 'thread_unstop': ('void', ['thread_t']),
    'thread_get_runq': ('processor_t', ['thread_t']),
    'lck_spin_lock_grp': ('void', ['lck_spin_t *', 'lck_grp_t *']),
    'lck_spin_unlock': ('void', ['lck_spin_t *']),
    'ml_set_interrupts_enabled': ('boolean_t', ['boolean_t']),
    'thread_block': ('wait_result_t', ['thread_continue_t']),
    'lck_mtx_try_lock': ('boolean_t', ['lck_mtx_t *']),
    'lck_mtx_unlock': ('void', ['lck_mtx_t *']),
}
PIN_FIELDS = {
    'thread': (0x7b0, {
        'sched_lock': ('ThreadSchedLock', 'simple_lock_data_t'),
        'state': ('ThreadState', 'int'), 'sched_mode': ('ThreadMode', 'sched_mode_t'),
        'saved_mode': ('ThreadSavedMode', 'sched_mode_t'), 'sched_pri': ('ThreadPriority', 'int16_t'),
        'suspend_count': ('ThreadHolds', 'int16_t'), 'bound_processor': ('ThreadBinding', 'processor_t'),
        'mutex': ('ThreadMutex', 'lck_mtx_t'), 'thread_id': ('ThreadTID', 'uint64_t'),
    }),
    'processor': (0x688, {
        'state': ('ProcessorState', 'processor_state_t'), 'cpu_id': ('ProcessorID', 'int'),
        'processor_inshutdown': ('ProcessorShutdown', '_Bool'),
    }),
}

def entries(text):
    return re.split(r'\n(?=0x[0-9a-fA-F]+:)', text)

def named(entry, name):
    return re.search(r'DW_AT_name\s*\("'+re.escape(name)+r'"\)', entry) is not None

def dtype(entry):
    value = re.search(r'DW_AT_type\s*\(0x[0-9a-fA-F]+ "([^"]+)"\)', entry)
    return value[1] if value else 'void'

def entry_offset(entry):
    return re.search(r'0x[0-9a-fA-F]+', entry)[0]

def verify_pinning(dwarf, profile):
    checked = {}
    for name, (size, fields) in PIN_FIELDS.items():
        candidates = [e for e in entries(dump(dwarf, '--name='+name))
                      if 'DW_TAG_structure_type' in e and named(e, name) and 'DW_AT_byte_size' in e]
        if not candidates:
            raise ValueError('missing complete KDK '+name)
        layout = dump(dwarf, '--debug-info='+entry_offset(candidates[0]), '--show-children')
        actual_size = re.search(r'DW_AT_byte_size\s*\((0x[0-9a-fA-F]+)\)', layout)
        if not actual_size or int(actual_size[1], 0) != size:
            raise ValueError('KDK pinning size mismatch '+name)
        members = [e for e in entries(layout) if re.match(r'0x[0-9a-fA-F]+:   DW_TAG_member', e)]
        for field, (key, kind) in fields.items():
            found = [e for e in members if named(e, field)]
            if len(found) != 1 or dtype(found[0]) != kind:
                raise ValueError('KDK pinning member/type mismatch '+name+'.'+field)
            offset = re.search(r'DW_AT_data_member_location\s*\((0x[0-9a-fA-F]+)\)', found[0])
            if not offset or int(offset[1], 0) != profile['pin_layout'][key]:
                raise ValueError('KDK pinning member offset mismatch '+name+'.'+field)
        if name == 'thread':
            active = [e for e in members if named(e, 'active')]
            if len(active) != 1 or dtype(active[0]) != 'uint32_t':
                raise ValueError('KDK thread active bitfield type mismatch')
            bits = re.search(r'DW_AT_bit_size\s*\((0x[0-9a-fA-F]+)\)', active[0])
            offset = re.search(r'DW_AT_data_bit_offset\s*\((0x[0-9a-fA-F]+)\)', active[0])
            if not bits or int(bits[1], 0) != 1 or not offset or int(offset[1], 0) != profile['pin_layout']['ThreadActive']*8:
                raise ValueError('KDK thread active bitfield mismatch')
        checked[name] = {'size': size, 'fields': list(fields)}
    for name, expected in PIN_FUNCTIONS.items():
        candidates = [e for e in entries(dump(dwarf, '--name='+name))
                      if 'DW_TAG_subprogram' in e and named(e, name)]
        if not candidates:
            raise ValueError('missing KDK helper '+name)
        signature = dump(dwarf, '--debug-info='+entry_offset(candidates[0]), '--show-children')
        parts = entries(signature)
        function = next(e for e in parts if re.match(r'0x[0-9a-fA-F]+: DW_TAG_subprogram', e))
        args = [dtype(e) for e in parts if re.match(r'0x[0-9a-fA-F]+:   DW_TAG_formal_parameter', e)]
        if (dtype(function), args) != expected:
            raise ValueError('KDK helper signature mismatch '+name)
    checked['helpers'] = list(PIN_FUNCTIONS)
    return checked

def verify(dwarf, kernel):
    preflight = runpy.run_path(str(ROOT/'tools/preflight-power.py'))
    profile = json.loads((ROOT/'kexts/BigSurfPower/kernel-profile.json').read_text())
    preflight['verify'](kernel.read_bytes(), profile)
    uuids = re.findall(r'UUID: ([0-9A-F-]+) \(([^)]+)\)', dump(dwarf, '--uuid'))
    if uuids != [(profile['uuid'], 'x86_64')]:
        raise ValueError('KDK RELEASE x86_64 UUID mismatch')
    result = {'uuid': profile['uuid'], 'types': {}}
    for name, names in [('pmDispatch_t', DISPATCH), ('pmCallBacks_t', CALLBACKS)]:
        typedef = dump(dwarf, '--name='+name)
        matches = re.findall(r'DW_AT_type\s*\((0x[0-9a-fA-F]+) "structure "\)', typedef)
        if not matches:
            raise ValueError('missing DWARF typedef '+name)
        for offset in matches:
            layout = dump(dwarf, '--debug-info='+offset, '--show-children')
            verify_layout(layout, names)
        result['types'][name] = {'size': len(names)*8, 'members': names}
    typedef = dump(dwarf, '--name=x86_lcpu_t')
    matches = re.findall(r'DW_AT_type\s*\((0x[0-9a-fA-F]+) "x86_lcpu"\)', typedef)
    if not matches:
        raise ValueError('missing DWARF x86_lcpu_t')
    for offset in matches:
        size, fields = parse_layout(dump(dwarf, '--debug-info='+offset, '--show-children'))
        members = dict(fields)
        if size != 0x98 or members.get('state') != 0x58 or members.get('rtcPop') != 0x60 or members.get('rtcDeadline') != 0x68:
            raise ValueError('KDK LCPU halt/timer layout mismatch')
    result['types']['x86_lcpu_t'] = {'size': 0x98, 'state': 0x58, 'rtcPop': 0x60, 'rtcDeadline': 0x68}
    result['pinning'] = verify_pinning(dwarf, profile)
    return result

def main():
    parser = argparse.ArgumentParser(description=__doc__)
    parser.add_argument('--dwarf', type=Path, default=ROOT/'build/kdk-25G241-expanded/KDK.pkg/Payload/System/Library/Kernels/kernel.dSYM/Contents/Resources/DWARF/kernel')
    parser.add_argument('--kernel', type=Path, default=ROOT/'private/cpus2-analysis/kernel-capture/BootKernelExtensions.kc')
    parser.add_argument('--output', type=Path)
    args = parser.parse_args()
    try:
        result = verify(args.dwarf, args.kernel)
        rendered = json.dumps(result, indent=2)+'\n'
        if args.output:
            with args.output.open('x') as stream:
                stream.write(rendered)
        print(rendered, end='')
    except (OSError, ValueError, KeyError, subprocess.CalledProcessError) as error:
        parser.exit(1, str(error)+'\n')

if __name__ == '__main__':
    main()
