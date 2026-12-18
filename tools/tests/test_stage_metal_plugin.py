import importlib.util, json, plistlib, stat, subprocess, tempfile, unittest
from pathlib import Path
from unittest.mock import patch

ROOT=Path(__file__).resolve().parents[2]
spec=importlib.util.spec_from_file_location('stage_metal', ROOT/'tools/stage-metal-plugin.py')
m=importlib.util.module_from_spec(spec); spec.loader.exec_module(m)
REAL_VERIFY=m.verify

class FakeRun:
    state={}; fail=None; stamp='trial'; ps=[]; checks=None; calls=[]
    def __init__(self, output, transport, holder):
        self.output=Path(output); self.output.mkdir(); self.record={}
    def guards(self, action, xe_stage=True): assert xe_stage is False; return FakeRun.checks or [{'pass':True}]
    def run(self, phase, name, script, **kwargs):
        s=self.state; FakeRun.calls.append((phase,name,script))
        if phase=='wait' and name=='processes': return 0, FakeRun.ps.pop(0) if FakeRun.ps else ''
        if phase=='cleanup': s.pop(next_path('incoming'),None); s.setdefault('cleaned',[]).append(script); return 0,''
        if phase=='before' and name=='types': return 0,''
        if name in ('load','daemon'):
            if self.fail=='daemon': return 1,''
            s['daemon']=phase=='daemon'; s.setdefault('scripts',[]).append(script); return 0,''
        if name=='hashes':
            import re
            path=next((p for p in sorted(s,key=len,reverse=True) if p in script),None)
            value=s.get(path)
            return 0, 'ABSENT' if value is None else ''.join(h+'  ./'+n+'\n' for n,h in value.items())
        if phase=='stage':
            FakeRun.stamp=json.loads((self.output/'receipt.json').read_text())['backup'].rsplit('/',1)[1]
            if next_path('incoming') in s.get('leftover',()): return 1,''   # the unpack's test ! -e
            s[next_path('incoming')]=dict(KIT); return 0,''
        if phase=='install' and name=='prepare': s[next_path('new')]=dict(KIT); return 0,''
        if phase=='install' and name=='place':
            before=s.pop(m.TARGET,None)
            if before is not None: s[next_path('backup')]=before
            if self.fail=='interrupt': return 1,''
            s[m.TARGET]=dict(KIT if self.fail!='verify' else BAD); return 0,''
        if phase=='rollback':
            if m.TARGET in s: s[next_path('installed')]=s.pop(m.TARGET)
            backup=next_path('backup')
            if backup in s: s[m.TARGET]=s.pop(backup)
            return 0,''
        raise AssertionError((phase,name,script))

def next_path(kind):
    st=FakeRun.stamp; base=m.BACKUPS+'/'+st
    return {'incoming':m.STAGING+'/metal-'+st+'/'+m.BUNDLE, 'new':'/Library/GPUBundles/.BigSurfMTLDriver.'+st+'.new',
            'backup':base+'/'+m.BUNDLE, 'installed':base+'/installed'}[kind]
KIT={'driver':'a'*64}; OLD={'old':'b'*64}; BAD={'bad':'c'*64}

def finish(run, result, reason): return result

class StagingTests(unittest.TestCase):
    def setUp(self):
        self.tmp=tempfile.TemporaryDirectory(); self.root=Path(self.tmp.name); self.kit=self.root/'kit'; self.kit.mkdir()
        self.patchers=[patch.object(m,'verify',return_value=(self.kit,{'files':KIT})), patch.dict(m.A, {'Run':FakeRun, 'finish':finish, 'select_profile':lambda x:None, 'sudo_sh':lambda s:s}), patch.dict(m.X,{'kit_tar':lambda kit:b'tar'})]
        for p in self.patchers: p.start()
        FakeRun.state={m.TARGET:dict(OLD)}; FakeRun.fail=None; FakeRun.stamp='trial'; FakeRun.ps=[]; FakeRun.checks=None; FakeRun.calls=[]
    def tearDown(self):
        for p in reversed(self.patchers): p.stop()
        self.tmp.cleanup()
    def run_install(self): return m.operate('install',self.kit,self.root/'trial',None,'D')
    def rollback(self): return m.operate('rollback',self.kit,self.root/'rollback',None,'D',self.root/'trial/receipt.json')
    def test_prepare_rejects_tampered_build_and_bad_signature(self):
        build=self.root/'build'; bundle=build/m.BUNDLE; (bundle/'Contents/MacOS').mkdir(parents=True)
        (bundle/'Contents/Info.plist').write_bytes(__import__('plistlib').dumps({'CFBundleIdentifier':'org.bigsurf.BigSurfMTLDriver','CFBundleExecutable':'BigSurfMTLDriver','NSPrincipalClass':'BigSurfMTLDevice'}))
        for name in m.BINARIES: (bundle/'Contents/MacOS'/name).write_text(name)
        files={m.BUNDLE+'/'+k:v for k,v in m.A['tree_hashes'](bundle).items()}
        (build/'build.json').write_text(json.dumps({'pass':True,'files':files}))
        with patch.object(m.subprocess,'run') as sign:
            manifest=m.prepare(build,self.root/'prepared'); self.assertGreaterEqual(sign.call_count,12)
            self.assertEqual(manifest['daemon']['sha256'],m.sha(self.root/'prepared'/m.FILL_PLIST_NAME))
            self.assertFalse((self.root/'prepared'/m.BUNDLE/'Contents/Resources/libnvmtl_translate.dylib.sha256').exists())
            with patch.object(m,'check_bundle'):
                REAL_VERIFY(self.root/'prepared'); (self.root/'prepared'/m.FILL_PLIST_NAME).write_bytes(b'tampered')
                with self.assertRaises(ValueError): REAL_VERIFY(self.root/'prepared')
        (bundle/'Contents/MacOS'/m.BINARIES[0]).write_text('tampered')
        with self.assertRaises(ValueError): m.prepare(build,self.root/'tampered')
        (bundle/'Contents/MacOS'/m.BINARIES[0]).write_text(m.BINARIES[0])
        with patch.object(m.subprocess,'run',side_effect=m.subprocess.CalledProcessError(1,'codesign')):
            with self.assertRaises(m.subprocess.CalledProcessError): m.prepare(build,self.root/'bad-signature')

    def test_decoder_is_signed_before_the_plugin_and_hashed(self):
        build=self.root/'build'; bundle=build/m.BUNDLE; (bundle/'Contents/MacOS').mkdir(parents=True)
        (bundle/'Contents/Info.plist').write_bytes(__import__('plistlib').dumps({'CFBundleIdentifier':'org.bigsurf.BigSurfMTLDriver','CFBundleExecutable':'BigSurfMTLDriver','NSPrincipalClass':'BigSurfMTLDevice'}))
        for name in m.BINARIES+('libbsvstub.dylib','libbsvdec_vt.dylib','libbsvenc_vt.dylib'): (bundle/'Contents/MacOS'/name).write_text(name)
        (build/'build.json').write_text(json.dumps({'pass':True,'files':{m.BUNDLE+'/'+k:v for k,v in m.A['tree_hashes'](bundle).items()}}))
        with patch.object(m.subprocess,'run') as sign:
            manifest=m.prepare(build,self.root/'prepared')
        signed=[Path(c.args[0][-1]).name for c in sign.call_args_list if c.args[0][:2]==['codesign','--force']]
        self.assertLess(signed.index('libbsvdec_vt.dylib'),signed.index('BigSurfMTLDriver'))
        self.assertLess(signed.index('libbsvenc_vt.dylib'),signed.index('BigSurfMTLDriver'))
        self.assertIn('libbsvstub.dylib',signed)
        self.assertIn('Contents/MacOS/libbsvdec_vt.dylib',manifest['files'])
        self.assertIn('Contents/MacOS/libbsvenc_vt.dylib',manifest['files'])

    def test_translator_sidecar_names_the_signed_file(self):
        import struct
        dest=self.root/'sidecar'; (dest/'Contents/MacOS').mkdir(parents=True)
        uuid=bytes(range(16)); lc_seg=struct.pack('<II',0x19,72)+bytes(64); lc_uuid=struct.pack('<II',0x1b,24)+uuid
        dylib=dest/'Contents/MacOS/libnvmtl_translate.dylib'
        dylib.write_bytes(struct.pack('<IiiIIIII',0xfeedfacf,0x01000007,3,6,2,96,0,0)+lc_seg+lc_uuid+b'code')
        m.write_translator_sidecar(dest)
        self.assertEqual((dest/'Contents/Resources/libnvmtl_translate.dylib.sha256').read_text(),
                         '00010203-0405-0607-0809-0A0B0C0D0E0F '+m.sha(dylib)+'\n')
        dylib.write_bytes(struct.pack('<IiiIIIII',0xfeedfacf,0x01000007,3,6,1,72,0,0)+lc_seg)   # no LC_UUID
        (dest/'Contents/Resources/libnvmtl_translate.dylib.sha256').unlink(); m.write_translator_sidecar(dest)
        self.assertFalse((dest/'Contents/Resources/libnvmtl_translate.dylib.sha256').exists())
    def test_install_and_restore_original(self):
        self.assertEqual(self.run_install(),'recorded'); self.assertEqual(FakeRun.state[m.TARGET],KIT)
        self.assertEqual(self.rollback(),'removed'); self.assertEqual(FakeRun.state[m.TARGET],OLD)
        self.assertEqual(FakeRun.state[next_path('installed')],KIT)
    def test_interruption_and_bad_post_install_are_recoverable(self):
        for failure in ('interrupt','verify'):
            with self.subTest(failure=failure), tempfile.TemporaryDirectory() as temp:
                self.root=Path(temp); FakeRun.state={m.TARGET:dict(OLD)}; FakeRun.fail=failure
                self.assertEqual(self.run_install(),'failed'); self.assertEqual(self.rollback(),'removed')
                self.assertEqual(FakeRun.state[m.TARGET],OLD)
                if failure=='verify': self.assertEqual(FakeRun.state[next_path('installed')],BAD)
    def test_install_loads_fill_daemon_and_rollback_removes_it(self):
        manifest={'files':KIT,'daemon':{'plist':m.FILL_PLIST_NAME,'sha256':'d'*64}}
        with patch.object(m,'verify',return_value=(self.kit,manifest)):
            self.assertEqual(self.run_install(),'recorded'); self.assertTrue(FakeRun.state['daemon'])
            script=FakeRun.state['scripts'][-1]
            self.assertIn('d'*64,script); self.assertIn('chmod 1733',script); self.assertIn(m.FILL_PLIST,script)
            self.assertEqual(self.rollback(),'removed'); self.assertFalse(FakeRun.state['daemon']); self.assertEqual(FakeRun.state[m.TARGET],OLD)
            FakeRun.state={m.TARGET:dict(OLD)}; FakeRun.fail='daemon'; self.root=self.root/'again'; self.root.mkdir()
            self.assertEqual(self.run_install(),'failed'); self.assertEqual(FakeRun.state[m.TARGET],KIT)
    def test_install_repairs_missing_nir_publication_directory(self):
        # R17 installed the NIR filler with an older staging tool: the store
        # existed, but nircache did not. Execute the production install shell,
        # doubling only privileged ownership and launchd at the host boundary.
        store=self.root/'store'; store.mkdir()
        for name in ('aircache','spvcache','recipes','spool'):
            (store/name).mkdir(mode=0o777)
        (store/'recipes/retained').write_text('recipe')
        self.assertFalse((store/'nircache').exists())
        incoming=self.root/m.FILL_PLIST_NAME
        incoming.write_bytes(plistlib.dumps(m.fill_plist()))
        installed=self.root/'installed.plist'; alternate=self.root/'alternate-spool'
        ownership=self.root/'ownership'; launch=self.root/'launch'
        with patch.multiple(m,STORE=str(store),SPOOL_ALT=str(alternate),FILL_PLIST=str(installed)):
            script=m.store_script(str(incoming),m.sha(incoming))
        script=script.replace('/Library/Logs/BigSurf',str(self.root/'logs'))
        doubles=(
            'chown() { test "$1" = root:wheel || return 91; shift; printf "%s\\n" "$@" >> '+m.q(str(ownership))+'; }; '
            'install() { test "$1 $2 $3 $4 $5 $6" = "-m 0644 -o root -g wheel" || return 92; '
            '/usr/bin/install -m "$2" "$7" "$8"; }; '
            'launchctl() { printf "%s\\n" "$*" >> '+m.q(str(launch))+'; }; ')
        subprocess.run(['/bin/sh','-c',doubles+script],check=True,capture_output=True)
        protected=[store]+[store/name for name in ('aircache','spvcache','nircache','recipes')]
        for directory in protected:
            self.assertTrue(directory.is_dir())
            self.assertEqual(stat.S_IMODE(directory.stat().st_mode),0o755)
        for directory in (store/'spool',alternate):
            self.assertEqual(stat.S_IMODE(directory.stat().st_mode),0o1733)
        self.assertEqual(set(ownership.read_text().splitlines()),
                         {str(p) for p in protected+[store/'spool',alternate]})
        self.assertEqual((store/'recipes/retained').read_text(),'recipe')
        self.assertEqual(stat.S_IMODE(installed.stat().st_mode),0o644)
        daemon=plistlib.loads(installed.read_bytes())
        # System LaunchDaemons default to root: the protected 0755 cache is
        # writable by the filler, never by plugin clients. Exit 75 is retried
        # through unsuccessful-exit KeepAlive, bounded by the spawn throttle.
        self.assertNotIn('UserName',daemon); self.assertNotIn('GroupName',daemon)
        self.assertEqual(daemon['KeepAlive'],{'SuccessfulExit':False})
        self.assertEqual(daemon['ThrottleInterval'],30)
        self.assertTrue(daemon['RunAtLoad'])
        self.assertIn('bootstrap system '+str(installed),launch.read_text())

    def test_daemon_bootstrap_waits_for_the_old_job_to_go(self):
        # #880: the place step's rename started a fill through WatchPaths, bootout returned during its teardown and
        # the one bootstrap failed 5. The production shell retries once a second, a bounded number of times.
        incoming=self.root/m.FILL_PLIST_NAME; incoming.write_bytes(plistlib.dumps(m.fill_plist()))
        with patch.multiple(m,STORE=str(self.root/'store'),SPOOL_ALT=str(self.root/'alt'),FILL_PLIST=str(self.root/'d.plist')):
            script=m.store_script(str(incoming),m.sha(incoming))
        script=script.replace('/Library/Logs/BigSurf',str(self.root/'logs'))
        for failures,ok in ((2,True),(m.BOOTSTRAP_TRIES,False)):
            with self.subTest(failures=failures):
                count=self.root/f'count-{failures}'; count.write_text('')
                doubles=('chown() { :; }; install() { /usr/bin/install -m "$2" "$7" "$8"; }; sleep() { :; }; '
                         'launchctl() { test "$1" = bootstrap || return 0; echo x >> '+m.q(str(count))+'; '
                         'test "$(wc -l < '+m.q(str(count))+')" -gt '+str(failures)+' || { echo "Bootstrap failed: 5: Input/output error" >&2; return 5; }; }; ')
                r=subprocess.run(['/bin/sh','-c',doubles+script],capture_output=True)
                self.assertEqual(r.returncode==0,ok,r.stderr)
                self.assertEqual(len(count.read_text().splitlines()),min(failures+1,m.BOOTSTRAP_TRIES))

    def test_owner_decisions_select_fill_arguments(self):
        plist=m.fill_plist(); args=plist['ProgramArguments']
        self.assertEqual(set(plist['EnvironmentVariables']),{'NVMTL_AIRCACHE','NVMTL_SPVCACHE_MAX_MB'})
        self.assertIn('--ac-only',args); self.assertIn('com.apple.notifyd.matching',plist['LaunchEvents'])
        self.assertNotIn('--notify-user',args); self.assertNotIn('--export',args)
        with patch.multiple(m,FILL_AC_ONLY=False,FILL_NOTIFY_USER=True,FILL_EXPORT_DIR='/tmp/recipes'):
            plist=m.fill_plist(); args=plist['ProgramArguments']
            self.assertNotIn('--ac-only',args); self.assertNotIn('com.apple.notifyd.matching',plist['LaunchEvents'])
            self.assertIn('--notify-user',args); self.assertEqual(args[args.index('--export')+1],'/tmp/recipes')
    def test_tampered_backup_refuses_restore(self):
        self.assertEqual(self.run_install(),'recorded'); FakeRun.state[next_path('backup')]=BAD
        self.assertEqual(self.rollback(),'refused'); self.assertEqual(FakeRun.state[m.TARGET],KIT)

    def test_reused_basename_stages_in_its_own_folder_and_cleans_up(self):
        # run Z8: an earlier run with the same --output basename left metal-<basename> in the staging folder
        old=m.STAGING+'/metal-trial/'+m.BUNDLE
        FakeRun.state['leftover']={old}
        self.assertEqual(self.run_install(),'recorded'); self.assertEqual(FakeRun.state[m.TARGET],KIT)
        first=FakeRun.stamp; self.assertRegex(first,r'^trial-\d{8}T\d{6}Z-[0-9a-f]{6}$')
        self.assertNotIn(next_path('incoming'),FakeRun.state)   # removed after the install
        self.assertEqual(FakeRun.state['cleaned'],["rm -rf "+m.q(m.STAGING+'/metal-'+first)])
        receipt=json.loads((self.root/'trial/receipt.json').read_text())
        self.assertEqual(receipt['staging'],m.STAGING+'/metal-'+first)
        self.assertEqual(self.rollback(),'removed'); self.assertEqual(FakeRun.state[m.TARGET],OLD)
        # the same basename again: another folder, backup and prepared copy
        self.root=self.root/'again'; self.root.mkdir()
        self.assertEqual(self.run_install(),'recorded'); self.assertNotEqual(FakeRun.stamp,first)
        self.assertTrue(FakeRun.stamp.startswith('trial-'))
        self.assertTrue(all(len(m.run_stamp(Path('x'*80)))<=64 for _ in range(3)))
    def test_failed_install_keeps_its_staging_folder(self):
        FakeRun.fail='verify'
        self.assertEqual(self.run_install(),'failed'); self.assertNotIn('cleaned',FakeRun.state)
        self.assertIn(next_path('incoming'),FakeRun.state)

class ProfilerWaitTests(unittest.TestCase):
    PROFILER=['/usr/sbin/system_profiler -xml -micro','/usr/sbin/system_profiler -nospawn -xml SPAirPortDataType -detailLevel full']
    def wait(self, ps):
        FakeRun.ps=['\n'.join(p) for p in ps]; FakeRun.calls=[]
        t=[0.0]; slept=[]
        def sleep(d): slept.append(d); t[0]+=d
        run=FakeRun.__new__(FakeRun)
        return m.wait_profilers(run, clock=lambda: t[0], sleep=sleep), slept
    def test_boot_time_profiler_exits_within_the_wait(self):
        (waited,readers),slept=self.wait([self.PROFILER,self.PROFILER[:1],['/sbin/launchd']])
        self.assertEqual((waited,readers,slept),(10.0,[],[5,5]))
    def test_profiler_still_running_after_120_s_is_returned(self):
        (waited,readers),slept=self.wait([self.PROFILER]*40)
        self.assertEqual((waited,readers),(120.0,self.PROFILER)); self.assertEqual(sum(slept),120)
    def test_other_readers_do_not_wait(self):
        (waited,readers),slept=self.wait([self.PROFILER+['/usr/bin/kmutil load -p x']])
        self.assertEqual((waited,slept),(0.0,[])); self.assertEqual(len(readers),3)
        (waited,readers),slept=self.wait([[]])
        self.assertEqual((waited,readers,slept),(0.0,[],[]))
    def test_refusal_names_what_it_saw(self):
        checks=[{'check':'AUX-LEASE','pass':True,'value':'D'},
                {'check':'AUX-NO-CONFIG-READER','pass':False,'value':self.PROFILER[:1]}]
        why=m.refusal(checks,120.0)
        self.assertEqual(why,'guard failed (AUX-NO-CONFIG-READER: ["/usr/sbin/system_profiler -xml -micro"] still '
                             'running after waiting 120.0 s for system_profiler); nothing changed')
    def test_operate_waits_then_refuses_with_the_reading(self):
        with tempfile.TemporaryDirectory() as d, patch.object(m,'verify',return_value=(Path(d),{'files':KIT})), \
             patch.dict(m.A,{'Run':FakeRun,'finish':lambda run,state,why:(state,why),'select_profile':lambda x:None}), \
             patch.object(m,'READER_WAIT_S',0):
            FakeRun.ps=['\n'.join(self.PROFILER)]
            FakeRun.checks=[{'check':'AUX-NO-CONFIG-READER','pass':False,'value':self.PROFILER}]
            state,why=m.operate('install',Path(d),Path(d)/'out',None,'D')
            self.assertEqual(state,'refused'); self.assertIn('system_profiler -xml -micro',why)
            self.assertFalse(any(c[0]=='stage' for c in FakeRun.calls))
        FakeRun.checks=None

class XeStageGuardTests(unittest.TestCase):
    """The real stage-auxkc Run.guards over a Surface double: the Metal install leaves out AUX-NO-XE-STAGE (it runs no
    kmutil), so it never reads the xe state, and keeps every other guard; the AuxKC actions do refuse a busy
    BigSurfXe (test_stage_auxkc, the xe-running and xe-gated cases)."""
    class Surface:
        host='surface'; sudo_password='pw'
        def __init__(self, lease): self.lease=lease; self.calls=[]
        def run(self, command, data=None, timeout=300, secret=False):
            self.calls.append(command); G=m.A['GUARDS']
            out={G['lease']: json.dumps({'holder':self.lease}) if self.lease else '',
                 G['processes']: '/usr/sbin/sshd -i\n',
                 G['xe-service']: plistlib.dumps([{'BigSurfXeState':'running:2'}]).decode()}.get(command)
            # the first step after the guards (the target type check) fails, so the double changes nothing
            return subprocess.CompletedProcess(command, 0 if out is not None else 1, (out or '').encode(), b'')
    def operate(self, lease):
        d=tempfile.TemporaryDirectory(); self.addCleanup(d.cleanup); surface=self.Surface(lease)
        with patch.object(m,'verify',return_value=(Path(d.name),{'files':KIT})):
            m.operate('install',Path(d.name),Path(d.name)/'out',surface,'D')
        return surface, json.loads((Path(d.name)/'out/record.json').read_text())
    def test_install_passes_while_xe_runs_a_stage(self):
        surface,record=self.operate('D')
        self.assertEqual(record['why'],'existing target has unsupported file types')   # past the guards
        self.assertEqual({c['check'] for c in record['guards']},{'AUX-LEASE','AUX-NO-MEASUREMENT','AUX-NO-CONFIG-READER'})
        self.assertTrue(all(c['pass'] for c in record['guards']))
        self.assertNotIn(m.A['GUARDS']['xe-service'],surface.calls)
    def test_install_without_the_lease_is_refused(self):
        surface,record=self.operate(None)
        self.assertEqual(record['state'],'refused'); self.assertTrue(record['why'].startswith('guard failed (AUX-LEASE: null)'))
        self.assertEqual(len(surface.calls),3)   # profiler wait, lease, processes: nothing else ran

if __name__=='__main__': unittest.main()
