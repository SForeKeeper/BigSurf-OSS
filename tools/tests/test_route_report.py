"""#619 route report: job timeouts counted once across the ring and the unified log, their owner found by pid or by
XNU's 16-character comm, and the --since window. Run with python3 -I."""
import runpy, unittest
from pathlib import Path

R = runpy.run_path(str(Path(__file__).resolve().parents[1] / 'route-report.py'))
# Lines of a timeout ring capture, shortened.
RING = [
    'BigSurfXe: kmsg t_ms=445852 lvl=5 drmn0: [drm] GT0: Timedout job: seqno=4294967172, lrc_seqno=4294967172, guc_id=71, flags=0x0 in tex-array-half-p [1344]',
    'BigSurfXe: v1 seq=137 t_ms=445852 stage=0 ev=step rc=0 what=job-timeout gt=0 engine=rcs0 guc-id=71 flags=0x0 q-state=0x43',
    'BigSurfXe: v1 seq=138 t_ms=445852 stage=0 ev=step rc=0 what=job-timeout-verdict gt=0 engine=rcs0 guc-id=71 verdict=ban ban=1 pid=1344 comm=tex-array-half-p eq-id=1 jobs=4',
    'BigSurfXe: v1 seq=139 t_ms=445852 stage=0 ev=step rc=0 what=job-timeout gt=0 engine=rcs0 guc-id=71 flags=0x0 q-state=0xe51',
    'BigSurfXe: v1 seq=140 t_ms=445853 stage=0 ev=step rc=0 what=job-timeout-verdict gt=0 engine=rcs0 guc-id=71 verdict=ban ban=1 pid=1344 comm=tex-array-half-p eq-id=1 jobs=4',
    'BigSurfXe: v1 seq=141 t_ms=445900 stage=0 ev=step rc=0 what=job-timeout gt=0 engine=rcs0 guc-id=9 flags=0x0',
    'BigSurfXe: v1 seq=142 t_ms=445901 stage=0 ev=step rc=0 what=job-timeout-verdict gt=0 engine=rcs0 guc-id=9 verdict=ban pid=214 comm=WindowServer',
]
EPOCH = {'2026-11-13 00:10:00': 1000, '2026-11-13 00:20:00': 2000}


class RouteReportTests(unittest.TestCase):
    def test_timeouts_once_with_owner(self):
        klog = ['2026-11-13 00:10:00.123 Df kernel[0:1f2] ' + RING[1], '2026-11-13 00:10:00.124 Df kernel[0:1f2] ' + RING[2],
                '2026-11-13 00:20:00.500 Df kernel[0:1f2] ' + RING[5], '2026-11-13 00:20:00.501 Df kernel[0:1f2] ' + RING[6]]
        t = R['timeouts'](RING, klog)
        self.assertEqual([(x['seq'], x['guc'], x['pid'], x['comm'], x['verdict']) for x in t],
                         [(137, '71', '1344', 'tex-array-half-p', 'ban'), (139, '71', '1344', 'tex-array-half-p', 'ban'),
                          (141, '9', '214', 'WindowServer', 'ban')])
        self.assertEqual([x['when'] for x in t], ['2026-11-13 00:10:00', None, '2026-11-13 00:20:00'])
        # Since 00:15: only what the log has from then on.
        t = R['timeouts'](RING, klog, 1500, EPOCH.get)
        self.assertEqual([x['seq'] for x in t], [141])
        # A BigSurfXe without v1 timeout lines: xe's notice.
        t = R['timeouts']([RING[0]], [])
        self.assertEqual([(x['guc'], x['pid'], x['comm']) for x in t], [('71', '1344', 'tex-array-half-p')])

    def test_owner_file(self):
        files = [{'program': 'WindowServer', 'pid': 214}, {'program': 'tex-array-half-probe', 'pid': 99},
                 {'program': 'System Settings', 'pid': 7}]
        own = lambda pid, comm: R['owner_file']({'pid': pid, 'comm': comm}, files)
        self.assertIs(own('214', 'x'), files[0])                       # pid first
        self.assertIs(own('1344', 'tex-array-half-p'), files[1])      # a 16-character comm is a prefix
        self.assertIsNone(own('1344', 'tex-array'))                   # a shorter one is the whole name
        self.assertIsNone(own('5', 'System Setting'))
        self.assertIsNone(own(None, None))


if __name__ == '__main__':
    unittest.main()
