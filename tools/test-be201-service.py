#!/usr/bin/env python3
"""Test production service policy/exec with a verified offline AP process.

Does not install launchd files, use root, link the real IOKit entry point into
its harness, access a radio, or change system configuration.
"""
import argparse
import hashlib
import json
import os
from pathlib import Path
import plistlib
import shutil
import socket
import subprocess
import tempfile
import time

ROOT=Path(__file__).resolve().parents[1]


def digest(path):return hashlib.sha256(path.read_bytes()).hexdigest()


def broker_lifecycle(output,owned,package,binary,env,compiler,kernel_headers,upstream_defines,upstream_objects,fixture):
    """Run the production broker daemon (BrokerDaemon.c) with the real upstream
    supplicant and substituted AP. Only discovery, the Mach listener (host
    ControlServer fixture) and the kernel observer (unavailable) are replaced."""
    staged=package/'source'
    harness=output/'broker-harness'
    units=('BrokerDaemon.c','BrokerExecutor.c','ControlServer.c','ControlPolicy.c','SupplicantControl.c',
           'ServiceSupervisor.c','ServiceRuntime.c','ProfileStore.c','ServiceConfig.c','SecretStore.c','tests/BrokerHarness.c')
    subprocess.run(compiler+['-fblocks','-DBS_CONTROL_SERVER_TESTING',kernel_headers]+upstream_defines+
                   ['-I'+str(staged/'src/common')]+[str(owned/n) for n in units]+upstream_objects+
                   ['-framework','SystemConfiguration','-framework','CoreFoundation','-o',str(harness)],env=env,check=True)
    root=output/'broker';root.mkdir(mode=0o700)
    for name in ('bin','credentials'):(root/name).mkdir(mode=0o700)
    shutil.copyfile(binary,root/'bin/wpa_supplicant');(root/'bin/wpa_supplicant').chmod(0o700)
    mode={None:'wpa2','h2e':'sae-h2e','legacy':'sae','transition':'transition'}[fixture['sae_tested']]
    (root/'profiles.conf').write_text('network lab '+mode+' 6c6162 0 0\n');(root/'profiles.conf').chmod(0o600)
    subprocess.run([str(package/'package/bin/bigsurf-credential'),'put',str(root/'credentials'),'lab'],input=b'test-passphrase',check=True)
    replies=output/'broker-replies.jsonl';log_path=output/'broker.log';checks=[];transcript=[]
    log=log_path.open('wb')
    # The working directory (inherited by the supervised child) carries the
    # harness/peer terminal-fault marker; see BrokerHarness.c.
    daemon=subprocess.Popen([str(harness),str(root),str(replies)],env=env,stdin=subprocess.PIPE,stdout=log,
                            stderr=subprocess.STDOUT,cwd=str(root))
    def text():return log_path.read_text(errors='replace')
    def send(command):
        before=len(replies.read_text().splitlines()) if replies.exists() else 0
        daemon.stdin.write((command+'\n').encode());daemon.stdin.flush()
        end=time.monotonic()+45
        while time.monotonic()<end:
            lines=replies.read_text().splitlines() if replies.exists() else []
            if len(lines)>before:
                reply=json.loads(lines[before]);transcript.append(reply);assert reply.get('transport')!='lost',reply
                return reply
            if daemon.poll() is not None:raise RuntimeError('Broker exited: '+str(daemon.returncode))
            time.sleep(0.02)
        raise TimeoutError('No broker reply to '+command)
    def wait(predicate,what,timeout=60):
        end=time.monotonic()+timeout
        while time.monotonic()<end:
            status=send('status')
            if predicate(status):return status
            time.sleep(0.05)
        raise TimeoutError('Broker status never showed '+what)
    def authorized(n):return text().count('TEST_AP_AUTHORIZED connection='+str(n))
    def children():
        r=subprocess.run(['pgrep','-P',str(daemon.pid)],capture_output=True,text=True)
        return [int(x) for x in r.stdout.split()]
    try:
        end=time.monotonic()+60
        while authorized(6)<1:
            if time.monotonic()>end or daemon.poll() is not None:raise TimeoutError('Supervised supplicant never reached its stable connection')
            time.sleep(0.05)
        status=wait(lambda s:s['phase']==7 and s['service']==2,'COMPLETED/READY')
        # Substituted kernel is unobservable: COMPLETED is never reported as an authorized port.
        assert status['port']==0 and status['flags']==1 and status['radio']==0 and status['epoch_nonzero'],status
        assert status['ssid']=='6c6162' and status['generation']==0 and not status['operations']&(1<<6),status
        checks.append('broker STATUS reports supplicant COMPLETED without claiming port authorization when the kernel is unobserved')
        listed=send('list');assert listed['result']==0 and listed['count']==1 and listed['ssids'][0]['ssid']=='6c6162',listed
        assert send('status')['current']==1
        for _ in range(100):
            scan=send('scan')
            if scan['result']==0:break
            assert scan['result']==8 and scan['disposition']==0,scan;time.sleep(0.1)
        assert scan['result']==0 and scan['disposition']==1,scan
        for _ in range(100):
            results=send('results')
            if results['result']==0 and any(b['ssid']=='6c6162' for b in results['bss']):break
            time.sleep(0.1)
        lab=[b for b in results['bss'] if b['ssid']=='6c6162'][0]
        assert lab['frequency']==5180 and lab['security']&2 and not results['scan_flags']&1,results
        checks.append('SCAN TYPE=ONLY is accepted asynchronously and BSS iteration yields a typed snapshot with the AP')
        base=authorized(7)
        changed=send('priority 0 5')
        assert changed['result']==0 and changed['disposition']==2 and changed['generation']==1 and changed['handle_matches'],changed
        assert (root/'profiles.conf').read_text().startswith('bigsurf-profiles 2 1\n')
        station=(root/'runtime/station.conf').read_text();assert 'priority=5' in station and 'test-passphrase' not in station
        end=time.monotonic()+60
        while authorized(7)<=base:
            if time.monotonic()>end:raise TimeoutError('No fresh handshake after RECONFIGURE')
            time.sleep(0.05)
        wait(lambda s:s['phase']==7,'COMPLETED after RECONFIGURE')
        checks.append('SET_PRIORITY commits generation 1 (legacy store migrated), re-renders station.conf and RECONFIGURE applies it with a fresh handshake')
        gone=send('disconnect');assert gone['result']==0 and gone['disposition']==1,gone
        wait(lambda s:s['phase']==1,'DISCONNECTED')
        quiet=authorized(8);time.sleep(2)
        assert send('status')['phase']!=7 and authorized(8)==quiet
        checks.append('DISCONNECT is interface-wide and no automatic rejoin follows')
        joined=send('connect 0');assert joined['result']==0 and joined['disposition']==1 and joined['handle_matches'],joined
        end=time.monotonic()+60
        while authorized(8)<1:
            if time.monotonic()>end:raise TimeoutError('CONNECT produced no fresh handshake')
            time.sleep(0.05)
        status=wait(lambda s:s['phase']==7,'COMPLETED after CONNECT');assert status['target']==1 and status['current']==1
        checks.append('CONNECT selects the profile by id_str-mapped network ID and completes a fresh handshake')
        (child,)=children();os.kill(child,9)
        status=wait(lambda s:s['service']==3,'FAILED after child exit');assert status['error']==9,status
        time.sleep(2);assert not children() and send('status')['service']==3
        assert 'BigSurf supplicant terminated signal=9' in text()
        checks.append('child crash is reaped by the supervisor, reported as FAILED/CHILD_EXIT and never restarted automatically')
        sixes=authorized(6)
        restarted=send('connect 0');assert restarted['result']==0 and restarted['disposition']==1,restarted
        assert len(children())==1
        end=time.monotonic()+60
        while authorized(6)<=sixes:
            if time.monotonic()>end:raise TimeoutError('Explicit respawn never completed')
            time.sleep(0.05)
        status=wait(lambda s:s['phase']==7 and s['service']==2,'READY after explicit respawn')
        assert status['target']==1 and status['error'] in (0,),status
        checks.append('an authorized CONNECT explicitly respawns one supervised child that joins the selected profile')
        key=root/'profile-handles.key';st=key.lstat()
        assert st.st_size==32 and (st.st_mode&0o7777)==0o600 and st.st_nlink==1,st
        checks.append('the broker created its private 32-byte profile-handle key (0600, one link) at first start')
        # Terminal driver lease loss: every supplicant process now gets one
        # terminal ERROR from the substituted kernel, and the observer reports
        # no bound owner with an exhausted recovery budget.
        (first,)=children();fault=root/'bigsurf-test-terminal-fault';fault.write_text('');fault.chmod(0o600)
        end=time.monotonic()+90
        while 'stopping it; an authorized CONNECT' not in text():
            if time.monotonic()>end or daemon.poll() is not None:raise TimeoutError('Lease loss was never stopped')
            time.sleep(0.05)
        status=wait(lambda s:s['service']==3 and not children(),'FAILED after lease loss')
        assert status['error']==11 and status['flags']&2 and status['phase']==0,status
        log_text=text()
        assert log_text.count('TEST_TERMINAL_FAULT')==2,log_text.count('TEST_TERMINAL_FAULT')
        assert log_text.count('replacing it once')==1 and log_text.count('stopping it; an authorized CONNECT')==1
        assert 'bigsurf: driver lease lost: cause=kernel error code=' in log_text
        assert 'BigSurf supplicant replaced after driver lease loss' in log_text and first not in children()
        time.sleep(3);assert not children() and send('status')['service']==3 and text().count('TEST_TERMINAL_FAULT')==2
        checks.append('a terminal kernel ERROR disables the real upstream interface; the broker reports DRIVER_FAILED, replaces the lease-less child once, only stops the second within ten minutes and never loops')
        lost=send('scan');assert lost['result']==3 and lost['disposition']==0,lost
        fault.unlink()
        sixes=authorized(6)
        restarted=send('connect 0');assert restarted['result']==0 and restarted['disposition']==1,restarted
        end=time.monotonic()+60
        while authorized(6)<=sixes:
            if time.monotonic()>end:raise TimeoutError('Respawn after lease loss never completed')
            time.sleep(0.05)
        status=wait(lambda s:s['phase']==7 and s['service']==2,'READY after lease-loss respawn')
        assert status['error']==0 and status['target']==1,status
        relisted=send('list');assert relisted['result']==0 and send('status')['target']==1
        checks.append('after the stop, SCAN is UNAVAILABLE and one authorized CONNECT respawns a child that rebinds and completes a fresh handshake')
        radio=send('radio off');assert radio['result']==3 and radio['disposition']==0,radio
        checks.append('RADIO without a kernel observation is UNAVAILABLE and not committed')
        (child,)=children()
        daemon.send_signal(15);daemon.wait(timeout=15)
        assert daemon.returncode==0,daemon.returncode
        assert subprocess.run(['ps','-p',str(child)],capture_output=True).returncode!=0
        assert not (root/'runtime/control/en7').exists()
        import fcntl
        with (root/'runtime/service.lock').open('rb+') as lock:fcntl.flock(lock,fcntl.LOCK_EX|fcntl.LOCK_NB)
        checks.append('SIGTERM stops admission, terminates and reaps the child, removes its socket, releases the lock and exits 0')
    finally:
        if daemon.poll() is None:
            for pid in children():
                try:os.kill(pid,9)
                except ProcessLookupError:pass
            daemon.kill();daemon.wait(timeout=5)
        log.close()
    full=text()
    for marker in ('test-passphrase','ERROR: AddressSanitizer','runtime error:','TEST_AP_FAILURE','ThreadSanitizer'):
        assert marker not in full,marker
    assert 'test-passphrase' not in replies.read_text()
    return checks,{'harness_sha256':digest(harness),'transcript_entries':len(transcript),
                   'connections_logged':full.count('TEST_AP_AUTHORIZED connection='),'replies':str(replies),'log':str(log_path)}


def credential_lock_checks(output,owned,compiler,env):
    """bigsurf-credential refuses while a service holds the root's locks."""
    import fcntl
    tool=output/'credentialctl'
    subprocess.run(compiler+[str(owned/'SecretStore.c'),str(owned/'credentialctl.c'),'-o',str(tool)],env=env,check=True)
    root=output/'fixtures'/'cl';root.mkdir(mode=0o700);creds=root/'credentials';creds.mkdir(mode=0o700)
    checks=[]
    def put(value,expect):
        r=subprocess.run([str(tool),'put',str(creds),'lab'],input=value,env=env,capture_output=True,timeout=10)
        assert r.returncode==expect,(r.returncode,r.stderr)
        assert value not in r.stdout+r.stderr
        return r
    put(b'first-secret-1',0);assert (creds/'lab').read_bytes()==b'first-secret-1'
    for relative in ('profiles.lock','runtime/service.lock'):
        lock=root/relative;lock.parent.mkdir(mode=0o700,exist_ok=True)
        lock.touch(mode=0o600);lock.chmod(0o600)
        put(b'second-secret-2',0)
        with lock.open('rb+') as held:
            fcntl.flock(held,fcntl.LOCK_EX|fcntl.LOCK_NB)
            r=put(b'blocked-secret-3',3);assert b'in use by the running WiFi service' in r.stderr
            r=subprocess.run([str(tool),'remove',str(creds),'lab'],env=env,capture_output=True,timeout=10)
            assert r.returncode==3 and (creds/'lab').exists()
        assert (creds/'lab').read_bytes()==b'second-secret-2'
        checks.append('bigsurf-credential refuses put/remove while '+relative+' is held, and works once it is free')
    lock=root/'profiles.lock';lock.unlink();lock.symlink_to(root/'runtime/service.lock')
    r=put(b'link-secret-4',1);assert b'locks rejected' in r.stderr;lock.unlink()
    lock.touch(mode=0o644);lock.chmod(0o644);r=put(b'mode-secret-5',1);assert b'locks rejected' in r.stderr
    assert (creds/'lab').read_bytes()==b'second-secret-2'
    checks.append('bigsurf-credential rejects a symlinked or permissive lock file instead of ignoring it')
    return checks


def tree(root):
    """Snapshot of every entry below root: type, mode and file hash."""
    result={}
    for path in sorted(root.rglob('*')):
        st=path.lstat();kind='l' if path.is_symlink() else 'd' if path.is_dir() else 'f'
        result[str(path.relative_to(root))]=(kind,st.st_mode&0o7777,st.st_uid,
            digest(path) if kind=='f' else os.readlink(path) if kind=='l' else None)
    return result


def installer_checks(output,package,owned,compiler,env):
    """Offline installer/uninstaller tests against owned fake roots (--root).
    Not exercised here: root ownership changes, launchctl, pgrep and
    networksetup, which only run in the real (root) mode."""
    pkg=package/'package';manifest=json.loads((package/'build.json').read_text())
    installer=pkg/'install/bigsurf-wifi-install';uninstaller=pkg/'install/bigsurf-wifi-uninstall'
    probe=output/'install-layout-probe'
    subprocess.run(compiler+[str(owned/n) for n in ('SecretStore.c','ServiceConfig.c','ProfileStore.c',
                   'tests/InstallLayoutProbe.c')]+['-o',str(probe)],env=env,check=True)
    base=output/'installer';base.mkdir(mode=0o700)
    clean={'PATH':'/usr/bin:/bin','HOME':str(base),'TMPDIR':str(output)}
    uid=os.getuid();checks=[];transcript=[]
    service_rel='Library/Application Support/BigSurf/WiFi'
    # Optional menu-bar app: real bundle under Apps/, a link in /Applications.
    ui_files={k:v for k,v in manifest['package_files'].items() if k.startswith('ui/') or k=='launchd/org.bigsurf.wifi.ui.plist'}
    ui=bool(ui_files)
    apps='Library/Application Support/BigSurf/Apps';app=apps+'/BigSurfWiFi.app'
    agent='Library/LaunchAgents/org.bigsurf.wifi.ui.plist';applink='Applications/BigSurf WiFi.app'
    ui_dirs={'Library/LaunchAgents','Applications'} if ui else set()
    # The log directory is kept (with any log) unless --purge; system dirs stay.
    log_dirs={'Library/Logs','private','private/etc','private/etc/newsyslog.d'}
    def run(script,*args,expect=0):
        r=subprocess.run([str(script),*map(str,args)],env=clean,capture_output=True,text=True,timeout=120)
        transcript.append({'command':[Path(script).name,*map(str,args)],'rc':r.returncode,'stdout':r.stdout,'stderr':r.stderr})
        assert r.returncode==expect,(script,args,r.returncode,r.stdout,r.stderr)
        return r
    serial=[0]
    def fresh(mode=0o755):
        serial[0]+=1;root=base/('r'+str(serial[0]));root.mkdir(mode=mode);root.chmod(mode);return root
    def layout_ok(root):
        r=subprocess.run([str(probe),str(root/service_rel)],env=env,capture_output=True,text=True,timeout=10)
        assert r.returncode==0,(r.stdout,r.stderr);(root/service_rel/'profiles.lock').unlink()
        return r.stdout.strip()
    # Refusals that never touch anything.
    r=run(installer,expect=1);assert 'must be run as root' in r.stderr
    r=run(uninstaller,expect=1);assert 'must be run as root' in r.stderr
    target=fresh();(base/'link').symlink_to(target)
    for bad,message in (('relative','absolute'),(str(target)+'/../'+target.name,'canonical'),(str(target)+'/','canonical'),
                        (str(base/'link'),'symbolic links'),(str(base/'missing'),'existing directory'),('/','must not be /'),
                        (str(target)+' x','unsupported characters')):
        for script in (installer,uninstaller):
            r=run(script,'--root',bad,expect=1);assert message in r.stderr,(bad,r.stderr)
    assert not any(target.iterdir())
    checks.append('installer and uninstaller refuse to run without root, and --root refuses relative, non-canonical, symlinked, missing, / and unusual paths')
    # Fresh install.
    root=fresh();r=run(installer,'--root',root)
    assert 'Package verified' in r.stdout and 'Created an empty version-2 profile store.' in r.stdout and 'launchctl skipped' in r.stdout
    service=root/service_rel;support=root/'Library/Application Support/BigSurf'
    expected={'Library/Application Support/BigSurf':('d',0o755),service_rel:('d',0o700),service_rel+'/bin':('d',0o700),
              service_rel+'/credentials':('d',0o700),service_rel+'/profiles.conf':('f',0o600),
              'Library/Application Support/BigSurf/bin':('d',0o755),
              'Library/Application Support/BigSurf/bin/bigsurf-wifi':('f',0o755),
              'Library/Application Support/BigSurf/bin/bigsurf-wifi-uninstall':('f',0o755),
              'Library/Application Support/BigSurf/wifi-install.receipt':('f',0o644),
              'Library/LaunchDaemons/org.bigsurf.wifi.plist':('f',0o644),'usr/local/bin/bigsurf-wifi':('f',0o755),
              'Library/Logs/BigSurf':('d',0o755),'private/etc/newsyslog.d':('d',0o755),
              'private/etc/newsyslog.d/org.bigsurf.wifi.conf':('f',0o644)}
    for name in ('bigsurf-wifid','wpa_supplicant','wpa_cli','bigsurf-credential'):expected[service_rel+'/bin/'+name]=('f',0o700)
    app_sources={}
    if ui:
        for d in (apps,app,app+'/Contents','Library/LaunchAgents','Applications'):expected[d]=('d',0o755)
        for source in ui_files:
            if not source.startswith('ui/'):continue
            installed=apps+'/'+source[3:];app_sources[installed]=source
            expected[installed]=('f',0o755 if '/Contents/MacOS/' in source else 0o644)
            parent=str(Path(installed).parent)
            while parent!=app:expected[parent]=('d',0o755);parent=str(Path(parent).parent)
        expected[agent]=('f',0o644)
    snapshot=tree(root)
    for path,(kind,mode) in expected.items():
        assert snapshot[path][:3]==(kind,mode,uid),(path,snapshot[path])
    for path,entry in snapshot.items():
        assert '.bigsurf-install.' not in path and '.bigsurf-old.' not in path and entry[2]==uid,path
        assert entry[0]!='l' or (ui and path==applink and entry[3]==str(root/app)),path
        if entry[0]=='f':assert os.stat(root/path).st_nlink==1,path
    if ui:
        assert {p for p in snapshot if p.startswith(app+'/') and snapshot[p][0]=='f'}==set(app_sources),'exact app bundle'
        for installed,source in app_sources.items():assert snapshot[installed][3]==ui_files[source],installed
        assert snapshot[agent][3]==ui_files['launchd/org.bigsurf.wifi.ui.plist']
        subprocess.run(['codesign','--verify','--strict','--deep',str(root/app)],check=True)
    sources={service_rel+'/bin/'+n:'bin/'+n for n in ('bigsurf-wifid','wpa_supplicant','wpa_cli','bigsurf-credential')}
    sources.update({'Library/Application Support/BigSurf/bin/bigsurf-wifi':'bin/bigsurf-wifi','usr/local/bin/bigsurf-wifi':'bin/bigsurf-wifi',
                    'Library/Application Support/BigSurf/bin/bigsurf-wifi-uninstall':'install/bigsurf-wifi-uninstall',
                    'Library/LaunchDaemons/org.bigsurf.wifi.plist':'launchd/org.bigsurf.wifi.plist',
                    'private/etc/newsyslog.d/org.bigsurf.wifi.conf':'newsyslog/org.bigsurf.wifi.conf'})
    for installed,source in sources.items():assert snapshot[installed][3]==manifest['package_files'][source],installed
    assert (service/'profiles.conf').read_bytes()==b'bigsurf-profiles 2 1\n'
    receipt=(support/'wifi-install.receipt').read_text().splitlines()
    assert len(receipt)==(4 if ui else 3) and receipt[0]=='bigsurf-wifi-receipt 1' and receipt[2]=='client 1 '+manifest['package_files']['bin/bigsurf-wifi']
    if ui:assert receipt[3]=='ui 1 '+ui_files['ui/BigSurfWiFi.app/Contents/MacOS/BigSurfWiFi']
    for line in (support/'bin/bigsurf-wifi-uninstall').read_text().splitlines()[:1]:assert line=='#!/bin/sh'
    assert layout_ok(root)=='generation=1 count=0 legacy=0'
    checks.append('install creates the exact private layout (0700 root/bin/credentials, 0700 binaries, 0600 store, 0755 client, 0644 descriptor) with manifest hashes, single links and no staging leftovers')
    checks.append('the installed tree passes the service\'s own SecretStore/ProfileStore policy and loads as an explicit empty version-2 store (generation 1)')
    if ui:checks.append('install places the exact signed menu-bar app (0755 directories and executable, 0644 resources, manifest hashes, codesign verifies) under BigSurf/Apps, a 0644 LaunchAgent, and one /Applications link to it; the receipt records the app')
    # Idempotent reinstall; existing stores are never rewritten.
    r=run(installer,'--root',root);assert 'Keeping the existing version-2 profile store (generation 1).' in r.stdout
    assert tree(root)==snapshot
    store=service/'profiles.conf';store.write_bytes(b'bigsurf-profiles 2 7\nprofile p-1 open 6c6162 0 0 -\n')
    r=run(installer,'--root',root);assert 'generation 7' in r.stdout
    assert store.read_bytes()==b'bigsurf-profiles 2 7\nprofile p-1 open 6c6162 0 0 -\n'
    assert layout_ok(root)=='generation=7 count=1 legacy=0'
    store.write_bytes(b'network lab open 6c6162 0 0\n');r=run(installer,'--root',root);assert 'legacy profile store' in r.stdout
    assert store.read_bytes()==b'network lab open 6c6162 0 0\n' and layout_ok(root)=='generation=0 count=1 legacy=1'
    checks.append('reinstall is idempotent (identical tree) and keeps existing version-2 and legacy stores byte-for-byte')
    # Unsafe existing state is refused before anything changes.
    secret=service/'credentials/c-1';secret.write_bytes(b'fixture-secret-value');secret.chmod(0o644)
    before=tree(root);r=run(installer,'--root',root,expect=1);assert 'must have mode 0600' in r.stderr and tree(root)==before
    secret.chmod(0o600);store.chmod(0o644);r=run(installer,'--root',root,expect=1);assert 'must have mode 0600' in r.stderr
    store.chmod(0o600)
    # The broker-created profile-handle key gets the same private-file policy.
    key=service/'profile-handles.key';key_bytes=bytes(range(32))
    key.write_bytes(key_bytes);key.chmod(0o644)
    before=tree(root);r=run(installer,'--root',root,expect=1);assert 'must have mode 0600' in r.stderr and tree(root)==before
    key.chmod(0o600);key.write_bytes(key_bytes+b'x')
    before=tree(root);r=run(installer,'--root',root,expect=1);assert 'must be 32 bytes' in r.stderr and tree(root)==before
    key.unlink();key.symlink_to(store)
    before=tree(root);r=run(installer,'--root',root,expect=1);assert 'symbolic link' in r.stderr and tree(root)==before
    key.unlink();key.write_bytes(key_bytes);key.chmod(0o600)
    r=run(installer,'--root',root);assert key.read_bytes()==key_bytes and (key.stat().st_mode&0o7777)==0o600
    checks.append('install validates an existing profile-handle key (mode, size, no symlink), changing nothing on refusal, and never rewrites it')
    for out in transcript:assert 'fixture-secret-value' not in out['stdout']+out['stderr']
    other=fresh();creds=other/service_rel/'credentials';creds.mkdir(mode=0o700,parents=True)
    for d in (other/'Library',other/'Library/Application Support',other/'Library/Application Support/BigSurf'):d.chmod(0o755)
    (other/service_rel).chmod(0o700);(creds/'c-9').write_bytes(b'x');(creds/'c-9').chmod(0o600)
    before=tree(other);r=run(installer,'--root',other,expect=1);assert 'refusing to initialize' in r.stderr and tree(other)==before
    linked=fresh();(linked/'Library/Application Support/BigSurf').mkdir(parents=True);(linked/'elsewhere').mkdir()
    (linked/service_rel).symlink_to(linked/'elsewhere');before=tree(linked)
    r=run(installer,'--root',linked,expect=1);assert 'symbolic link' in r.stderr and tree(linked)==before
    writable=fresh(0o775);r=run(installer,'--root',writable,expect=1);assert 'writable by group' in r.stderr and not any(writable.iterdir())
    checks.append('install refuses permissive credentials or store, credentials without a store, a symlinked service root and a group-writable prefix, changing nothing')
    # Tampered packages are refused before anything changes.
    for damage in ('byte','extra','link','missing'):
        copy=base/('pkg-'+damage);shutil.copytree(pkg,copy,symlinks=True)
        if damage=='byte':
            data=bytearray((copy/'bin/wpa_cli').read_bytes());data[len(data)//2]^=1;(copy/'bin/wpa_cli').write_bytes(bytes(data))
        elif damage=='extra':(copy/'bin/extra').write_bytes(b'x')
        elif damage=='link':(copy/'licenses/OpenSSL-LICENSE.txt').unlink();(copy/'licenses/OpenSSL-LICENSE.txt').symlink_to('/etc/hosts')
        else:(copy/'install/bigsurf-wifi-uninstall').unlink()
        target=fresh();r=run(copy/'install/bigsurf-wifi-install','--root',target,expect=1)
        assert not any(target.iterdir()),damage
        assert ('differs from the manifest' if damage=='byte' else 'unexpected package entry' if damage=='extra'
                else 'missing or not regular') in r.stderr,(damage,r.stderr)
    checks.append('a flipped byte, extra file, symlinked or missing package file is refused before any change')
    if ui:
        # Menu-bar app: tampered bundle, unsafe or foreign existing state, stale files.
        copy=base/'pkg-app';shutil.copytree(pkg,copy,symlinks=True)
        exe=copy/'ui/BigSurfWiFi.app/Contents/MacOS/BigSurfWiFi';data=bytearray(exe.read_bytes());data[len(data)//3]^=1
        exe.write_bytes(bytes(data));target=fresh()
        r=run(copy/'install/bigsurf-wifi-install','--root',target,expect=1)
        assert 'differs from the manifest' in r.stderr and not any(target.iterdir())
        (copy/'ui/BigSurfWiFi.app/Contents/MacOS/BigSurfWiFi').unlink();target=fresh()
        r=run(copy/'install/bigsurf-wifi-install','--root',target,expect=1);assert not any(target.iterdir())
        linked_apps=fresh();(linked_apps/'Library/Application Support/BigSurf').mkdir(parents=True);(linked_apps/'elsewhere').mkdir()
        (linked_apps/apps).symlink_to(linked_apps/'elsewhere');before=tree(linked_apps)
        r=run(installer,'--root',linked_apps,expect=1);assert 'symbolic link' in r.stderr and tree(linked_apps)==before
        foreign=fresh();(foreign/applink).mkdir(parents=True);(foreign/applink/'mine').write_text('x')
        for d in (foreign/'Applications',foreign/applink):d.chmod(0o755)
        r=run(installer,'--root',foreign);assert 'is not ours and was left alone' in r.stdout
        assert (foreign/applink/'mine').read_text()=='x'
        assert (foreign/'Library/Application Support/BigSurf/wifi-install.receipt').read_text().splitlines()[3].startswith('ui 0 ')
        r=run(uninstaller,'--root',foreign);assert 'kept '+str(foreign/applink) in r.stderr and (foreign/applink/'mine').exists()
        assert not (foreign/app).exists() and not (foreign/agent).exists()
        stale=root/app/'Contents/Resources';stale.mkdir();(stale/'old.txt').write_text('stale')
        (root/app/'Contents/Info.plist').write_text('modified');before=snapshot
        r=run(installer,'--root',root);assert not stale.exists()
        assert {p:v for p,v in tree(root).items() if p.startswith(app)}=={p:v for p,v in before.items() if p.startswith(app)}
        checks.append('the menu-bar app: a tampered or missing bundle file is refused before any change; a symlinked Apps directory is refused; a foreign /Applications entry is left alone (install and uninstall) and recorded; reinstall replaces a modified bundle exactly, dropping stale files')
    # /usr/local/bin that others can write is left alone.
    shared=fresh();(shared/'usr/local/bin').mkdir(parents=True);(shared/'usr/local').chmod(0o755);(shared/'usr/local/bin').chmod(0o777)
    r=run(installer,'--root',shared);assert 'not copied to /usr/local/bin' in r.stdout and not (shared/'usr/local/bin/bigsurf-wifi').exists()
    assert (shared/'Library/Application Support/BigSurf/wifi-install.receipt').read_text().splitlines()[2].startswith('client 0 ')
    checks.append('the client is not written into a /usr/local/bin that others can modify; the receipt records that')
    # Uninstall keeps saved networks unless --purge; idempotent.
    runtime=service/'runtime';(runtime/'control').mkdir(parents=True,mode=0o700);(runtime/'station.conf').write_text('x')
    import socket as socketmodule
    sock=socketmodule.socket(socketmodule.AF_UNIX,socketmodule.SOCK_DGRAM)
    socket_path=runtime/'control/en7'
    if len(str(socket_path))<100:sock.bind(str(socket_path))
    sock.close()
    r=run(uninstaller,'--root',root);assert 'Kept saved networks' in r.stdout
    left=tree(root)
    assert set(left)=={'Library','Library/Application Support','Library/Application Support/BigSurf',service_rel,
                       service_rel+'/credentials',service_rel+'/credentials/c-1',service_rel+'/profiles.conf',
                       service_rel+'/profile-handles.key',
                       'Library/LaunchDaemons','usr','usr/local','usr/local/bin','Library/Logs/BigSurf'}|ui_dirs|log_dirs,sorted(left)
    assert secret.read_bytes()==b'fixture-secret-value' and store.read_bytes()==b'network lab open 6c6162 0 0\n'
    assert key.read_bytes()==key_bytes
    r=run(uninstaller,'--root',root);assert tree(root)==left
    checks.append('uninstall removes descriptor, binaries, runtime state and clients'+(', the menu-bar app, its LaunchAgent and /Applications link' if ui else '')+', keeps profiles, credentials and the handle key, and is idempotent')
    r=run(installer,'--root',root);assert 'legacy profile store' in r.stdout and secret.read_bytes()==b'fixture-secret-value'
    assert key.read_bytes()==key_bytes
    (root/'usr/local/bin/bigsurf-wifi').write_bytes(b'not ours');(root/'usr/local/bin/bigsurf-wifi').chmod(0o755)
    r=run(support/'bin/bigsurf-wifi-uninstall','--root',root,'--purge','--remove-network-service')
    assert 'kept '+str(root)+'/usr/local/bin/bigsurf-wifi' in r.stderr and 'would remove the "BigSurf WiFi" network service' in r.stdout
    assert set(tree(root))=={'Library','Library/Application Support','Library/LaunchDaemons','usr','usr/local','usr/local/bin',
                             'usr/local/bin/bigsurf-wifi'}|ui_dirs|log_dirs
    run(uninstaller,'--root',root,'--purge')
    for out in transcript:assert 'fixture-secret-value' not in out['stdout']+out['stderr']
    checks.append('reinstall after uninstall keeps the store and handle key; the installed uninstaller with --purge deletes profiles, credentials and the key, never removes a client it did not install, only reports the network service in test mode, and repeats cleanly')
    (output/'installer-transcript.json').write_text(json.dumps(transcript,indent=2)+'\n')
    return checks,{'runs':len(transcript),'transcript':str(output/'installer-transcript.json'),
                   'menu_bar_app':ui,
                   'not_tested':'root ownership (chown root:wheel), launchctl bootout/bootstrap (system and console gui domains), pgrep/pkill process checks, networksetup'}


def main():
    parser=argparse.ArgumentParser(description=__doc__)
    parser.add_argument('--output',type=Path,required=True,help='Use a short path, e.g. build/svc01, for Darwin sockets')
    parser.add_argument('--peer',type=Path,help='Completed --credential-store process test build (required in full mode)')
    parser.add_argument('--package-build',type=Path,help='Verified package build (required in full mode; in unit mode it adds the SupplicantControl suite against its staged upstream wpa_ctrl)')
    parser.add_argument('--unit-only',action='store_true',help='Run foundational host tests only; package and lifecycle are not tested')
    args=parser.parse_args();output=args.output.resolve()
    if output==ROOT/'refs' or ROOT/'refs' in output.parents:raise SystemExit('No output inside refs/')
    if os.geteuid()==0:raise SystemExit('Run service tests without root privileges')
    if len(str(output/'fixtures'/'case.XXXXXX'))>72:
        raise SystemExit('Use a shorter output path for private service fixtures')
    if not args.unit_only and (args.peer is None or args.package_build is None):
        parser.error('--peer and --package-build are required unless --unit-only is selected')
    peer=args.peer.resolve() if args.peer else None
    package=args.package_build.resolve() if args.package_build else None
    if not args.unit_only and len(str(output/'root'))>71:raise SystemExit('Use a shorter output path for Darwin control sockets')
    fixture=None;binary=None;manifest=None
    if not args.unit_only:
        fixture=json.loads((peer/'tests.json').read_text());binary=peer/'source/wpa_supplicant/wpa_supplicant'
        assert fixture['external_credentials_tested'] and not fixture['credential_failure_tested']
        assert fixture['sae_tested'] in (None,'h2e','legacy','transition') and fixture['architecture']=='x86_64'
        assert digest(binary)==fixture['binary_sha256']
        for path,expected in fixture['inputs'].items():assert digest(Path(path))==expected,('Stale peer',path)
        manifest=json.loads((package/'build.json').read_text())
    if package is not None and manifest is None:manifest=json.loads((package/'build.json').read_text())
    staged_upstream={}
    if package is not None:
        # Hash-verify the staged upstream units against the package manifest
        # (release identity) before they are compiled into any test.
        if manifest.get('tool_sha256')!=digest(ROOT/'tools/build-be201-supplicant.py'):
            raise SystemExit('Package was built by a different build tool revision')
        for relative in ('src/common/wpa_ctrl.c','src/common/wpa_ctrl.h','src/utils/os_unix.c'):
            staged=package/'source'/relative
            if staged.is_symlink() or digest(staged)!=manifest['source_hashes'].get(relative):
                raise SystemExit('Staged upstream control source differs from the release manifest: '+relative)
            staged_upstream[relative]=digest(staged)
        if manifest.get('service_upstream_units')!={k:staged_upstream[k] for k in ('src/common/wpa_ctrl.c','src/utils/os_unix.c')}:
            raise SystemExit('Package broker upstream-unit record is incomplete or differs')
        adapted=package/'source/wpa_supplicant/ctrl_iface_unix.c'
        if manifest.get('adaptations',{}).get('source/wpa_supplicant/ctrl_iface_unix.c')!=digest(adapted):
            raise SystemExit('Control-socket send-buffer adaptation is not recorded for the staged source')
        text=adapted.read_text()
        if text.count('SO_SNDBUF, &sndbuf, sizeof(sndbuf)')!=2 or text.count('int sndbuf = 16384')!=2:
            raise SystemExit('Control-socket send-buffer adaptation differs from the expected 16 KiB raise')
    if not args.unit_only:
        if manifest.get('tool_sha256')!=digest(ROOT/'tools/build-be201-supplicant.py'):
            raise SystemExit('Package was built by a different build tool revision')
        expected_package_files={
            'bin/wpa_supplicant','bin/wpa_cli','bin/bigsurf-credential','bin/bigsurf-wifid','bin/bigsurf-wifi',
            'install/bigsurf-wifi-install','install/bigsurf-wifi-uninstall',
            'launchd/org.bigsurf.wifi.plist','newsyslog/org.bigsurf.wifi.conf','licenses/wpa_supplicant-COPYING',
            'licenses/wpa_supplicant-README','licenses/OpenSSL-LICENSE.txt'}
        # The menu-bar app (tools/build-be201-wifi-ui.py via --ui-build) is optional.
        ui_files=(manifest.get('ui_build') or {}).get('package_files',{})
        if set(manifest.get('package_files',{}))!=expected_package_files|set(ui_files):
            raise SystemExit('Package manifest has an incomplete or unexpected file inventory')
        if any(manifest['package_files'][path]!=value for path,value in ui_files.items()):
            raise SystemExit('Packaged app files differ from the UI build record')
        for path,expected in manifest['package_files'].items():
            if digest(package/'package'/path)!=expected:raise SystemExit('Package file differs from manifest: '+path)
        # The installer embeds the hash of every other package file.
        embedded={k:v for k,v in manifest['package_files'].items() if k!='install/bigsurf-wifi-install'}
        if manifest.get('installer_manifest')!=embedded:
            raise SystemExit('Installer manifest differs from the package inventory')
        installer_text=(package/'package/install/bigsurf-wifi-install').read_text()
        for path,expected in embedded.items():
            if installer_text.count(expected+'  '+path+'\n')!=1:raise SystemExit('Installer does not embed '+path)
        expected_service_inputs={
            'userspace/BigSurfSupplicant/ServiceConfig.c','userspace/BigSurfSupplicant/ServiceConfig.h',
            'userspace/BigSurfSupplicant/ProfileStore.c','userspace/BigSurfSupplicant/ProfileStore.h',
            'userspace/BigSurfSupplicant/ServiceRuntime.c','userspace/BigSurfSupplicant/ServiceRuntime.h',
            'userspace/BigSurfSupplicant/NetworkConfig.c','userspace/BigSurfSupplicant/NetworkConfig.h',
            'userspace/BigSurfSupplicant/servicemain.c','userspace/BigSurfSupplicant/DriverConnection.c',
            'userspace/BigSurfSupplicant/DriverConnection.h','userspace/BigSurfSupplicant/org.bigsurf.wifi.plist',
            'userspace/BigSurfSupplicant/ServiceSupervisor.c','userspace/BigSurfSupplicant/ServiceSupervisor.h',
            'userspace/BigSurfSupplicant/SupplicantControl.c','userspace/BigSurfSupplicant/SupplicantControl.h',
            'userspace/BigSurfSupplicant/MlScanInfo.h',
            'userspace/BigSurfSupplicant/ControlPolicy.c','userspace/BigSurfSupplicant/ControlPolicy.h',
            'userspace/BigSurfSupplicant/ControlProtocol.h','userspace/BigSurfSupplicant/ControlServer.c',
            'userspace/BigSurfSupplicant/ControlServer.h','userspace/BigSurfSupplicant/BrokerExecutor.c',
            'userspace/BigSurfSupplicant/BrokerExecutor.h','userspace/BigSurfSupplicant/BrokerDaemon.c',
            'userspace/BigSurfSupplicant/BrokerDaemon.h','userspace/BigSurfSupplicant/BrokerProduction.c',
            'userspace/BigSurfSupplicant/BrokerLog.h','userspace/BigSurfSupplicant/install/org.bigsurf.wifi.newsyslog.conf',
            'userspace/BigSurfSupplicant/ControlClient.c','userspace/BigSurfSupplicant/ControlClient.h',
            'userspace/BigSurfSupplicant/WifiCli.h','userspace/BigSurfSupplicant/wificlient.c',
            'userspace/BigSurfSupplicant/install/bigsurf-wifi-install.in',
            'userspace/BigSurfSupplicant/install/bigsurf-wifi-uninstall',
            'kexts/BigSurfWiFi/src/SupplicantABI.h'}
        if set(manifest.get('service_inputs',{}))!=expected_service_inputs:
            raise SystemExit('Package service-input snapshot is incomplete or unexpected')
        for path,expected in manifest['service_inputs'].items():
            if digest(ROOT/path)!=expected:raise SystemExit('Package service input differs from snapshot: '+path)
    output.mkdir(mode=0o700,parents=True,exist_ok=False)
    owned=ROOT/'userspace/BigSurfSupplicant'
    paths=[owned/name for name in ('SecretStore.c','SecretStore.h','ServiceConfig.c','ServiceConfig.h',
           'ProfileStore.c','ProfileStore.h','ServiceRuntime.c','ServiceRuntime.h','NetworkConfig.c',
           'NetworkConfig.h','ControlPolicy.c','ControlPolicy.h','ControlProtocol.h','ControlServer.c',
           'ControlServer.h','BrokerLog.h','install/org.bigsurf.wifi.newsyslog.conf','tests/ControlServerTests.c','tests/ControlServerFixture.h','DriverConnection.h',
           'servicemain.c','tests/ServiceHarness.c','tests/ServiceConfigTests.c','tests/NetworkConfigTests.c',
           'tests/ProfileFormatTests.c','tests/ProfileStoreTests.c','tests/ServiceRuntimeTests.c',
           'tests/ControlPolicyTests.c','tests/ServiceMainTests.c','tests/ServiceExecProbe.c',
           'BrokerExecutor.c','BrokerExecutor.h','BrokerDaemon.c','BrokerDaemon.h','BrokerProduction.c',
           'ServiceSupervisor.c','ServiceSupervisor.h','SupplicantControl.c','SupplicantControl.h','MlScanInfo.h',
           'org.bigsurf.wifi.plist','tests/BrokerExecutorTests.c','tests/BrokerHarness.c',
           'tests/ServiceSupervisorTests.c','tests/ServiceSupervisorProbe.c','tests/SupplicantControlTests.c',
           'ControlClient.c','ControlClient.h','WifiCli.h','wificlient.c','credentialctl.c',
           'tests/ControlClientTests.c','tests/InstallLayoutProbe.c',
           'install/bigsurf-wifi-install.in','install/bigsurf-wifi-uninstall')]+[
           ROOT/'kexts/BigSurfWiFi/src/SupplicantABI.h',Path(__file__).resolve(),
           ROOT/'tools/build-be201-supplicant.py']
    inputs={str(p):digest(p) for p in paths}
    inputs.update({str(package/'source'/relative):value for relative,value in staged_upstream.items()})
    env=dict(os.environ,TMPDIR=str(output),ASAN_OPTIONS='detect_leaks=0:halt_on_error=1',UBSAN_OPTIONS='halt_on_error=1')
    compiler=['xcrun','clang','-std=c11','-Wall','-Wextra','-Werror','-arch','x86_64','-mmacosx-version-min=26.0','-g','-fsanitize=address,undefined','-fno-omit-frame-pointer']
    for names,name,frameworks in ((('ServiceConfig.c','tests/ServiceConfigTests.c'),'config-tests',()),
                       (('NetworkConfig.c','ServiceConfig.c','tests/NetworkConfigTests.c'),'network-tests',('-framework','SystemConfiguration','-framework','CoreFoundation')),
                       (('SecretStore.c','ServiceConfig.c','ControlPolicy.c','tests/ControlPolicyTests.c'),'control-tests',()),
                       (('SecretStore.c','ServiceConfig.c','ControlPolicy.c','ControlServer.c','tests/ControlServerTests.c'),
                        'control-server-tests',('-fblocks','-DBS_CONTROL_SERVER_TESTING','-framework','SystemConfiguration','-framework','CoreFoundation')),
                       (('ServiceConfig.c','tests/ProfileFormatTests.c'),'profile-format-tests',()),
                       (('SecretStore.c','ServiceConfig.c','ProfileStore.c','tests/ProfileStoreTests.c'),'profile-store-tests',()),
                       (('SecretStore.c','ServiceConfig.c','ProfileStore.c','ServiceRuntime.c','tests/ServiceRuntimeTests.c'),'service-runtime-tests',()),
                       (('SecretStore.c','ServiceConfig.c','ProfileStore.c','ServiceRuntime.c','tests/ServiceHarness.c'),'service',()),
                       (('tests/ServiceExecProbe.c',),'exec-probe',())):
        subprocess.run(compiler+[str(owned/n) for n in names]+list(frameworks)+['-o',str(output/name)],env=env,check=True)
    subprocess.run(compiler+['-fblocks','-c',str(owned/'ControlServer.c'),
                   '-o',str(output/'control-server-production.o')],env=env,check=True)
    main_object=output/'servicemain-production.o'
    subprocess.run(compiler+['-Dmain=BSServiceMain','-I'+str(ROOT/'kexts/BigSurfWiFi/src'),
                   '-c',str(owned/'servicemain.c'),'-o',str(main_object)],env=env,check=True)
    subprocess.run(compiler+[str(main_object),str(owned/'tests/ServiceMainTests.c'),
                   '-I'+str(ROOT/'kexts/BigSurfWiFi/src'),'-o',str(output/'service-main-tests')],env=env,check=True)
    kernel_headers='-I'+str(ROOT/'kexts/BigSurfWiFi/src')
    executor_units=[str(owned/n) for n in ('BrokerExecutor.c','ControlServer.c','ControlPolicy.c','ProfileStore.c',
                    'ServiceConfig.c','SecretStore.c','tests/BrokerExecutorTests.c')]
    xpc_frameworks=['-framework','SystemConfiguration','-framework','CoreFoundation']
    subprocess.run(compiler+['-fblocks','-DBS_CONTROL_SERVER_TESTING',kernel_headers]+executor_units+xpc_frameworks+
                   ['-o',str(output/'broker-executor-tests')],env=env,check=True)
    # ThreadSanitizer for the concurrent executor (x86_64, run under Rosetta on arm64 hosts).
    tsan=[c for c in compiler if not c.startswith('-fsanitize')]+['-fsanitize=thread']
    subprocess.run(tsan+['-fblocks','-DBS_CONTROL_SERVER_TESTING',kernel_headers]+executor_units+xpc_frameworks+
                   ['-o',str(output/'broker-executor-tsan')],env=env,check=True)
    client_units=[str(owned/n) for n in ('ControlClient.c','wificlient.c','BrokerExecutor.c','ControlServer.c',
                  'ControlPolicy.c','ProfileStore.c','ServiceConfig.c','SecretStore.c','tests/ControlClientTests.c')]
    subprocess.run(compiler+['-fblocks','-DBS_CONTROL_SERVER_TESTING','-DBS_WIFI_CLI_NO_MAIN',kernel_headers]+
                   client_units+xpc_frameworks+['-o',str(output/'control-client-tests')],env=env,check=True)
    # The shipped client compiles on its own (no test seams) with Werror.
    subprocess.run(compiler+['-fblocks']+[str(owned/n) for n in ('ControlClient.c','wificlient.c','ControlPolicy.c',
                   'ServiceConfig.c','SecretStore.c')]+['-o',str(output/'bigsurf-wifi')],env=env,check=True)
    plain=[c for c in compiler if not c.startswith('-fsanitize')]
    subprocess.run(plain+[str(owned/'tests/ServiceSupervisorProbe.c'),'-o',str(output/'supervisor-probe')],env=env,check=True)
    subprocess.run(compiler+[str(owned/n) for n in ('ServiceSupervisor.c','ServiceRuntime.c','ProfileStore.c','SecretStore.c',
                   'ServiceConfig.c','tests/ServiceSupervisorTests.c')]+['-o',str(output/'service-supervisor-tests')],env=env,check=True)
    # Broker production objects compile (without packaging) with Werror.
    for name in ('BrokerDaemon.c','BrokerProduction.c'):
        subprocess.run(compiler+['-fblocks',kernel_headers,'-c',str(owned/name),'-o',str(output/(name[:-2]+'-production.o'))],env=env,check=True)
    upstream_defines=['-D_DARWIN_C_SOURCE','-DCONFIG_CTRL_IFACE','-DCONFIG_CTRL_IFACE_UNIX','-DCONFIG_CTRL_IFACE_CLIENT_DIR="/var/empty"']
    upstream_objects=[]
    if package is not None:
        staged=package/'source'
        upstream_includes=['-I'+str(staged/'src'),'-I'+str(staged/'src/utils'),'-I'+str(staged/'src/common')]
        for relative in ('src/common/wpa_ctrl.c','src/utils/os_unix.c'):
            obj=output/('upstream-'+Path(relative).stem+'.o')
            subprocess.run(compiler+['-Wno-unused-parameter']+upstream_defines+upstream_includes+
                           ['-c',str(staged/relative),'-o',str(obj)],env=env,check=True)
            upstream_objects.append(str(obj))
        subprocess.run(compiler+['-DBS_SUPPLICANT_CONTROL_TESTING','-I'+str(owned)]+upstream_defines+
                       upstream_includes+[str(owned/n) for n in ('SupplicantControl.c','SecretStore.c',
                       'ServiceConfig.c','tests/SupplicantControlTests.c')]+upstream_objects+
                       ['-o',str(output/'supplicant-control-tests')],env=env,check=True)
    fixture_parent=output/'fixtures';fixture_parent.mkdir(mode=0o700)
    unit=subprocess.run([str(output/'config-tests')],env=env,text=True,capture_output=True,check=True)
    network=subprocess.run([str(output/'network-tests')],env=env,text=True,capture_output=True,check=True)
    control=subprocess.run([str(output/'control-tests')],env=env,text=True,capture_output=True,check=True)
    control_server=subprocess.run([str(output/'control-server-tests')],env=env,text=True,capture_output=True,check=True,timeout=60)
    format_test=subprocess.run([str(output/'profile-format-tests')],env=env,text=True,capture_output=True,check=True)
    profile_store=subprocess.run([str(output/'profile-store-tests'),str(fixture_parent)],env=env,text=True,capture_output=True,check=True)
    runtime_test=subprocess.run([str(output/'service-runtime-tests'),str(fixture_parent)],env=env,text=True,capture_output=True,check=True)
    main_test=subprocess.run([str(output/'service-main-tests')],env=env,text=True,capture_output=True,check=True)
    broker_fixtures=fixture_parent/'broker';broker_fixtures.mkdir(mode=0o700)
    executor_test=subprocess.run([str(output/'broker-executor-tests'),str(broker_fixtures)],env=env,text=True,
                                 capture_output=True,check=True,timeout=120)
    tsan_fixtures=fixture_parent/'tsan';tsan_fixtures.mkdir(mode=0o700)
    executor_tsan=subprocess.run(['arch','-x86_64',str(output/'broker-executor-tsan'),str(tsan_fixtures)],
                                 env=dict(env,TSAN_OPTIONS='halt_on_error=1'),text=True,capture_output=True,check=True,timeout=300)
    supervisor_fixtures=fixture_parent/'supervisor';supervisor_fixtures.mkdir(mode=0o700)
    supervisor_test=subprocess.run([str(output/'service-supervisor-tests'),str(output/'supervisor-probe'),str(supervisor_fixtures)],
                                   env=env,text=True,capture_output=True,check=True,timeout=300,stdin=subprocess.DEVNULL)
    client_fixtures=fixture_parent/'client';client_fixtures.mkdir(mode=0o700)
    client_test=subprocess.run([str(output/'control-client-tests'),str(client_fixtures)],env=env,text=True,
                               capture_output=True,check=True,timeout=300)
    credential_locks=credential_lock_checks(output,owned,compiler,env)
    installer=None
    if package is not None:installer=installer_checks(output,package,owned,compiler,env)
    control_adapter=None
    if package is not None:
        adapter_fixtures=output/'sc';adapter_fixtures.mkdir(mode=0o700)
        if len(str(adapter_fixtures))>=48:raise SystemExit('Use a shorter output path for SupplicantControl fixtures')
        control_adapter=subprocess.run([str(output/'supplicant-control-tests')],
                                       env=dict(env,BS_CONTROL_FIXTURE_BASE=str(adapter_fixtures)),
                                       text=True,capture_output=True,check=True,timeout=120)
    foundational={'configuration_tests':unit.stdout.strip(),'network_configuration_tests':network.stdout.strip(),
                  'control_policy_tests':control.stdout.strip(),'control_server_tests':control_server.stdout.strip(),
                  'profile_format_tests':format_test.stdout.strip(),
                  'profile_store_tests':profile_store.stdout.strip(),'service_runtime_tests':runtime_test.stdout.strip(),
                  'service_main_tests':main_test.stdout.strip(),
                  'broker_executor_tests':executor_test.stdout.strip(),
                  'broker_executor_tsan_tests':executor_tsan.stdout.strip(),
                  'service_supervisor_tests':supervisor_test.stdout.strip().splitlines()[0],
                  'control_client_tests':client_test.stdout.strip(),
                  'credential_lock_checks':credential_locks,
                  'installer_checks':installer[0] if installer else
                      'not run: unit mode without --package-build has no packaged installer',
                  'supplicant_control_tests':control_adapter.stdout.strip().splitlines()[-1] if control_adapter else
                      'not run: unit mode without --package-build has no verified staged wpa_ctrl'}
    for path,expected in inputs.items():
        if digest(Path(path))!=expected:raise SystemExit('Changed foundational test input: '+path)
    if args.unit_only:
        record={'verdict':'pass','scope':'foundational sanitized host tests only',
                'architecture':'x86_64','inputs_unchanged':True,
                'package_tested':False,'lifecycle_tested':False,'hardware_tested':False,
                'root_execution_tested':False,'launchd_loaded':False,'results':foundational,
                'supplicant_control_tested':control_adapter is not None,
                'installer_tested':installer is not None,'installer':installer[1] if installer else None,
                'inputs':inputs,'compiler':'clang x86_64 macOS 26.0 with ASan/UBSan/Werror; executor also TSan'}
        (output/'unit-evidence.json').write_text(json.dumps(record,indent=2)+'\n')
        for result in foundational.values():print(result if isinstance(result,str) else 'checks='+str(len(result)))
        print('PASS unit-only; package/lifecycle not tested; evidence=unit-evidence.json')
        return
    checks=[];root=output/'root';root.mkdir(mode=0o700)
    for name in ('bin','credentials'):(root/name).mkdir(mode=0o700)
    executable=root/'bin/wpa_supplicant';shutil.copyfile(output/'exec-probe',executable);executable.chmod(0o700)
    profile=root/'profiles.conf';mode={None:'wpa2','h2e':'sae-h2e','legacy':'sae','transition':'transition'}[fixture['sae_tested']]
    profile.write_text('network lab '+mode+' 6c6162 '+str(int(fixture.get('hidden_ssid_tested',False)))+' 0\n');profile.chmod(0o600)
    credential=package/'package/bin/bigsurf-credential'
    subprocess.run([str(credential),'put',str(root/'credentials'),'lab'],input=b'test-passphrase',check=True)
    launchenv=dict(env,BIGSURF_TEST_SENTINEL='must-not-survive',OPENSSL_CONF='/nonexistent/bigsurf-test.cnf')
    with (root/'canary').open('wb') as canary:
        child=subprocess.Popen([str(output/'service'),str(root)],env=launchenv,stdout=subprocess.PIPE,stderr=subprocess.PIPE,pass_fds=(canary.fileno(),))
        stdout,stderr=child.communicate(timeout=10);assert child.returncode==0,(stdout,stderr)
    probe=json.loads(stdout);assert probe['pid']==child.pid and all(probe[k]==1 for k in probe if k!='pid')
    checks.append('foreground exec keeps PID, strips inherited environment/fds, disables cores, applies private umask and retains exactly one lock fd')
    def rejected():
        r=subprocess.run([str(output/'service'),str(root)],env=env,capture_output=True,timeout=10)
        assert r.returncode==78,(r.returncode,r.stdout,r.stderr)
    original=profile.read_bytes();profile.write_bytes(b'psk=forbidden-secret\n');rejected();profile.write_bytes(original)
    profile.chmod(0o644);rejected();profile.chmod(0o600)
    profile.rename(root/'saved-profile');profile.symlink_to('saved-profile');rejected();profile.unlink();(root/'saved-profile').rename(profile)
    executable.chmod(0o755);rejected();executable.chmod(0o700)
    (root/'credentials/lab').rename(root/'credentials/saved');rejected();(root/'credentials/saved').rename(root/'credentials/lab')
    checks.append('malformed, permissive and symlinked profiles, unsafe executable mode and missing credentials reject startup')
    # Main's argument guard must run before configuration access or driver discovery.
    r=subprocess.run([str(package/'package/bin/bigsurf-wifid'),'--invalid'],capture_output=True,timeout=5)
    assert r.returncode==78
    checks.append('packaged production entry point rejects unexpected arguments before IOKit discovery')
    shutil.copyfile(binary,executable);executable.chmod(0o700)
    socket_path=root/'runtime/control/en7';runs=[]
    with tempfile.TemporaryDirectory(prefix='bs-svc-',dir='/tmp') as clients:
        def start(index):
            log=(output/('run-'+str(index)+'.log')).open('wb')
            child=subprocess.Popen([str(output/'service'),str(root)],env=launchenv,stdout=log,stderr=subprocess.STDOUT)
            client=socket.socket(socket.AF_UNIX,socket.SOCK_DGRAM);client.settimeout(0.5)
            client.bind(str(Path(clients)/str(index)))
            try:
                end=time.monotonic()+20
                connected=False
                while time.monotonic()<end:
                    if child.poll() is not None:raise RuntimeError('Service exited before connection: '+str(child.returncode))
                    try:
                        if not connected:client.connect(str(socket_path));connected=True
                        client.send(b'STATUS');status=client.recv(65536).decode()
                        if 'wpa_state=COMPLETED' in status:
                            assert ('key_mgmt=SAE' if fixture['sae_tested'] else 'key_mgmt=WPA2-PSK') in status
                            text=(output/('run-'+str(index)+'.log')).read_text()
                            assert 'TEST_AP_AUTHORIZED connection=1' in text
                            runs.append({'pid':child.pid,'fresh_handshake':True})
                            return child,client,log
                    except (OSError,TimeoutError):pass
                    time.sleep(0.05)
                raise TimeoutError('No completed protected connection')
            except BaseException:
                child.kill();child.wait(timeout=5);client.close();log.close();raise
        def stop(child,client,log,kill=False):
            try:
                if kill:child.kill()
                else:child.terminate()
                child.wait(timeout=10);assert child.returncode==(-9 if kill else 0)
            finally:
                if child.poll() is None:child.kill();child.wait(timeout=5)
                client.close();log.close()
        child,client,log=start(1)
        try:
            rejected();assert child.poll() is None
            checks.append('duplicate start is rejected while the real upstream process holds the instance lock')
        finally:stop(child,client,log)
        assert not socket_path.exists();checks.append('SIGTERM directly reaches upstream, exits cleanly and removes its control socket')
        child,client,log=start(2);stop(child,client,log,kill=True)
        assert socket_path.exists();checks.append('crash releases the instance lock while leaving a stale socket for restart handling')
        child,client,log=start(3);stop(child,client,log)
        checks.append('explicit restart after normal exit and SIGKILL performs fresh upstream authentication and keys')
    control=root/'runtime/control';control.mkdir(mode=0o700,exist_ok=True)
    (control/'en7').symlink_to(output/'unrelated');rejected();(control/'en7').unlink()
    (control/'en7').write_text('not a socket');rejected();(control/'en7').unlink()
    checks.append('unexpected control-socket symlink and regular file reject restart without deleting them')
    config=(root/'runtime/station.conf').read_text();assert 'psk=ext:lab' in config and 'test-passphrase' not in config
    assert (root/'runtime').stat().st_mode&0o7777==0o700
    for p in output.glob('run-*.log'):
        text=p.read_text();assert all(marker not in text for marker in ('test-passphrase','ERROR: AddressSanitizer','runtime error:','TEST_AP_FAILURE'))
    plist=plistlib.loads((package/'package/launchd/org.bigsurf.wifi.plist').read_bytes())
    assert plist['UserName']=='root' and plist['RunAtLoad'] and plist['KeepAlive'] is False and plist['Umask']==0o77
    assert plist['StandardErrorPath']=='/Library/Logs/BigSurf/wifi.log' and 'StandardOutPath' not in plist
    assert plist['ProgramArguments']==['/Library/Application Support/BigSurf/WiFi/bin/bigsurf-wifid']
    # The broker's bounded shutdown (5 s grace, 2 s reap, 1 s drain) fits ExitTimeOut.
    assert plist['MachServices']=={'org.bigsurf.wifi.control':True} and plist['ExitTimeOut']>=10
    checks.append('launchd descriptor declares only the control Mach service, no KeepAlive, and an exit timeout above the shutdown bound')
    broker_checks,broker_record=broker_lifecycle(output,owned,package,binary,env,compiler,kernel_headers,
                                                 upstream_defines,upstream_objects,fixture)
    checks.extend(broker_checks)
    for path,expected in inputs.items():assert digest(Path(path))==expected,('Changed test input',path)
    record={'verdict':'pass','hardware_tested':False,'launchd_loaded':False,'root_execution_tested':False,
            'scope':'production policy/files/lock/exec and real upstream SME with substituted IOKit/firmware/AP; root launchd/discovery boundary is replaced',
            'architecture':'x86_64','profiles':mode,**foundational,'checks':checks,
            'runs':runs,'broker':broker_record,'inputs':inputs,'peer_tests_sha256':digest(peer/'tests.json'),
            'package_manifest_sha256':digest(package/'build.json')}
    (output/'tests.json').write_text(json.dumps(record,indent=2)+'\n')
    print(unit.stdout.strip());print('PASS service lifecycle checks='+str(len(checks)))


if __name__=='__main__':main()
