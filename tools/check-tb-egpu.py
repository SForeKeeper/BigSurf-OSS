#!/usr/bin/env python3
"""Read the native CM, PCI allocator and active desktop for an eGPU on the given TRP.

Run with python3 -I. check emits JSON even for an incomplete attachment.
retired takes a successful check saved before unplug. Neither command probes PCI.
"""
import argparse
import ctypes
import json
import plistlib
import re
import struct
import subprocess
import sys


def services(cls, shallow=False):
    command = ['/usr/sbin/ioreg', '-a', '-r', '-c', cls]
    if cls == 'IOFramebuffer':
        # Monitor identity belongs to the IODisplay child. ioreg's class
        # filter prints only metadata for children unless -l is requested.
        command.append('-l')
    if shallow:
        command.extend(['-d', '1'])
    data = subprocess.check_output(command)
    return plistlib.loads(data) if data.strip() else []


def entries(nodes, parents=()):
    for node in nodes:
        yield node, parents
        yield from entries(node.get('IORegistryEntryChildren', ()), (*parents, node))


def pci_number(node, key):
    raw = node.get(key)
    return int.from_bytes(raw, 'little') if isinstance(raw, bytes) else raw


def memory_resources(node, key):
    # IOPCIConfigurator::constructAddressingProperties serializes native-endian cells.
    # BARs have five cells. Bridge ranges prepend a three-cell child address.
    records = []
    bridge = key == 'ranges'
    for cells in struct.iter_unpack('<8I' if bridge else '<5I', node.get(key, b'')):
        flags, hi, lo = cells[:3]
        if ((flags >> 24) & 3) not in (2, 3):
            continue
        start = (hi << 32) | lo
        size = (cells[-2] << 32) | cells[-1]
        rec = dict(start=start, size=size, prefetch=bool(flags & (1 << 30)))
        if bridge:
            rec['parent_start'] = (cells[4] << 32) | cells[5]
        else:
            rec['bar'] = flags & 255
            if rec['bar'] not in range(0x10, 0x28, 4):
                continue
        records.append(rec)
    return records


def covers(bar, size, bridges):
    # PCI permits a prefetchable BAR in ordinary memory space. Follow each
    # bridge translation toward the TRP and require the entire assigned BAR.
    if not bar or not size or not bar['start'] or bar['size'] < size:
        return False
    start = bar['start']
    for bridge in reversed(bridges):
        window = next((w for w in bridge['windows']
                       if (bar['prefetch'] or not w['prefetch']) and w['start'] <= start and
                       start + bar['size'] <= w['start'] + w['size']), None)
        if window is None:
            return False
        start = window['parent_start'] + start - window['start']
    return True


def active_displays():
    # CGGetActiveDisplayList supplies WindowServer's drawable desktops. On
    # Intel, CGDisplayIOServicePort can identify their framebuffer services.
    cg = ctypes.CDLL('/System/Library/Frameworks/CoreGraphics.framework/CoreGraphics')
    io = ctypes.CDLL('/System/Library/Frameworks/IOKit.framework/IOKit')
    cg.CGDisplayPixelsWide.restype = cg.CGDisplayPixelsHigh.restype = ctypes.c_size_t
    cg.CGDisplayIOServicePort.restype = ctypes.c_uint32
    count = ctypes.c_uint32()
    if cg.CGGetActiveDisplayList(0, None, ctypes.byref(count)):
        raise ValueError('WindowServer display list unavailable')
    displays = (ctypes.c_uint32 * count.value)()
    if cg.CGGetActiveDisplayList(len(displays), displays, ctypes.byref(count)):
        raise ValueError('WindowServer display list changed')
    result = []
    for display in displays[:count.value]:
        rid = ctypes.c_uint64()
        service = cg.CGDisplayIOServicePort(display)
        if service and io.IORegistryEntryGetRegistryEntryID(service, ctypes.byref(rid)):
            rid.value = 0
        result.append(dict(display=display, service=rid.value, online=bool(cg.CGDisplayIsOnline(display)),
                           width=cg.CGDisplayPixelsWide(display), height=cg.CGDisplayPixelsHigh(display),
                           vendor=cg.CGDisplayVendorNumber(display) & 0xffffffff,
                           product=cg.CGDisplayModelNumber(display) & 0xffffffff,
                           serial=cg.CGDisplaySerialNumber(display) & 0xffffffff))
    return result


def framebuffer_desktops(frames, displays):
    # Some WindowServer builds omit the service port. A monitor with a real
    # serial and a unique registry/desktop identity can still identify its head.
    frame_ids = {}
    monitors = {}
    clocked = {fb['IORegistryEntryID'] for fb in frames if fb.get('IOFBCurrentPixelClock', 0) > 0}
    for fb in frames:
        fid = fb['IORegistryEntryID']
        for node, _ in entries([fb]):
            frame_ids[node['IORegistryEntryID']] = fid
            serial = node.get('DisplaySerialNumber')
            if serial and node.get('DisplayVendorID') and node.get('DisplayProductID'):
                key = (node['DisplayVendorID'], node['DisplayProductID'], serial)
                monitors.setdefault(key, set()).add(fid)
    for display in displays:
        fb = frame_ids.get(display['service'])
        key = tuple(display[k] for k in ('vendor', 'product', 'serial'))
        if fb is None and len(monitors.get(key, ())) == 1 and sum(
                tuple(d[k] for k in ('vendor', 'product', 'serial')) == key for d in displays) == 1:
            candidate, = monitors[key]
            if candidate in clocked:
                fb = candidate
        display['framebuffer'] = fb


def bridge_reading(node):
    return dict(id=node['IORegistryEntryID'], hp_type=node.get('IOPCIHPType'),
                marker='PCI-Thunderbolt' in node, windows=memory_resources(node, 'ranges'))


def check(root_id):
    cms = services('BigSurfThunderbolt', shallow=True)
    boot = boot_uuid()
    report = dict(boot=boot, trp=root_id, tunnels=[], gpus=[], accepted=False)
    if not cms:
        report['reason'] = 'BigSurfThunderbolt service absent'
        return report
    report['routers'] = []
    for cm in cms:
        topology = cm.get('cm-topology', {})
        if topology.get('inventory-valid'):
            for key, router in topology.items():
                if key.startswith('router-') and router.get('route'):
                    report['routers'].append(dict(cm=cm['IORegistryEntryID'], **router))
        inventory = cm.get('cm-tunnels', {})
        if inventory.get('inventory-valid'):
            for tunnel in inventory.values():
                if (isinstance(tunnel, dict) and tunnel.get('protocol') == 'PCIe' and
                        tunnel.get('source-route') == 0 and tunnel.get('endpoints-enabled') and
                        tunnel.get('trp-registry-id') == root_id):
                    report['tunnels'].append(dict(cm=cm['IORegistryEntryID'], generation=inventory['attachment-generation'],
                                                  **{k: tunnel.get(k) for k in ('source', 'source-adapter',
                                                      'destination-route', 'creation-generation')}))
                    trp = 'TRP' + str(tunnel['trp-function'])
                    sample = cm.get('cm-pci', {}).get(trp, {})
                    report['trp_config_sample'] = {k: sample[k] for k in (
                        'bus-numbers', 'memory-base-limit', 'prefetch-base-limit',
                        'prefetch-base-high', 'prefetch-limit-high') if k in sample}
    root = next((n for n, _ in entries(services('IOPCIDevice')) if n['IORegistryEntryID'] == root_id), None)
    if not root:
        report['reason'] = 'selected root port absent'
        return report
    report['root'] = bridge_reading(root)
    frames = services('IOFramebuffer')
    frame_ids = {f['IORegistryEntryID'] for f in frames}
    desktops = active_displays()
    framebuffer_desktops(frames, desktops)
    report['active_displays'] = desktops
    for node, parents in entries([root]):
        if (node['IOObjectClass'] != 'IOPCIDevice' or pci_number(node, 'vendor-id') != 0x1002 or
                (pci_number(node, 'class-code') or 0) >> 16 != 3):
            continue
        bridges = [bridge_reading(p) for p in parents if (pci_number(p, 'class-code') or 0) >> 8 == 0x0604]
        requested = memory_resources(node, 'reg')
        assigned = {b['bar']: b for b in memory_resources(node, 'assigned-addresses')}
        bars = [dict(requested=req, assigned=assigned.get(req['bar']),
                     covered=covers(assigned.get(req['bar']), req['size'], bridges)) for req in requested]
        accelerators = [c['IORegistryEntryID'] for c in node.get('IORegistryEntryChildren', ())
                        if re.fullmatch(r'AMDRadeonX[456]000_.*GraphicsAccelerator', c['IOObjectClass'])]
        heads = [n['IORegistryEntryID'] for n, _ in entries([node]) if n['IORegistryEntryID'] in frame_ids]
        online = [d['display'] for d in desktops if d['framebuffer'] in heads and d['online'] and d['width'] and d['height']]
        tunnelled = node.get('IOPCITunnelled') is True
        accepted = bool(report['tunnels'] and bridges and bridges[0]['id'] == root_id and tunnelled and
                        bars and all(b['covered'] for b in bars) and accelerators and online)
        slot = node.get('AAPL,slot-name')
        if isinstance(slot, bytes):
            slot = slot.rstrip(b'\0').decode('utf-8', errors='replace')
        gpu = dict(id=node['IORegistryEntryID'], device=pci_number(node, 'device-id'), tunnelled=tunnelled,
                   load_controller=node.get('LoadController'), load_accelerator=node.get('LoadAccelerator'),
                   built_in=pci_number(node, 'built-in'), slot_name=slot,
                   drivers=[c['IOObjectClass'] for c in node.get('IORegistryEntryChildren', ())],
                   bridges=bridges, bars=bars, accelerators=accelerators, framebuffers=heads,
                   desktop_displays=online, accepted=accepted)
        report['gpus'].append(gpu)
        report['accepted'] |= accepted
    if report['accepted']:
        # PCI publication and WindowServer use different registries. An NHI
        # attachment change across their snapshots invalidates the correlation.
        epochs = {c['IORegistryEntryID']: c.get('cm-tunnels', {}) for c in services('BigSurfThunderbolt', shallow=True)}
        if any(not epochs.get(t['cm'], {}).get('inventory-valid') or
               epochs[t['cm']].get('attachment-generation') != t['generation'] for t in report['tunnels']):
            report.update(accepted=False, reason='CM attachment changed during the reading')
    return report


def boot_uuid():
    return subprocess.check_output(['/usr/sbin/sysctl', '-n', 'kern.bootsessionuuid'], text=True).strip()


def retired(before):
    # Check the whole registry so reparenting an old accelerator cannot pass.
    # The CM which owned it must also have completed the attachment change.
    if not before['accepted'] or before['boot'] != boot_uuid():
        raise ValueError('a successful reading from this boot is required')
    tree = subprocess.check_output(['/usr/sbin/ioreg', '-p', 'IOService', '-w', '0'])
    ids = {int(rid, 16) for rid in re.findall(rb'<class [^,\n]+, id (0x[0-9a-fA-F]+),', tree)}
    old = {rid for gpu in before['gpus'] if gpu['accepted']
           for rid in [gpu['id'], *gpu['accelerators'], *gpu['framebuffers']]}
    surviving = sorted(ids & old)
    now = {cm['IORegistryEntryID']: cm.get('cm-tunnels', {}) for cm in services('BigSurfThunderbolt', shallow=True)}
    changed = all(now.get(t['cm'], {}).get('inventory-valid') and
                  now[t['cm']]['attachment-generation'] != t['generation'] for t in before['tunnels'])
    return dict(accepted=bool(old) and changed and before['trp'] in ids and not surviving,
                cm_attachment_changed=changed, surviving_ids=surviving)


def main():
    parser = argparse.ArgumentParser(description=__doc__)
    commands = parser.add_subparsers(dest='command', required=True)
    commands.add_parser('check').add_argument('trp', type=lambda s: int(s, 0), help='trp-registry-id from cm-tunnels')
    commands.add_parser('retired').add_argument('reading', type=argparse.FileType('r'))
    args = parser.parse_args()
    result = check(args.trp) if args.command == 'check' else retired(json.load(args.reading))
    print(json.dumps(result, indent=2))
    return 0 if result['accepted'] else 1


if __name__ == '__main__':
    try:
        sys.exit(main())
    except (KeyError, OSError, ValueError, struct.error, subprocess.CalledProcessError) as error:
        sys.exit(str(error))
