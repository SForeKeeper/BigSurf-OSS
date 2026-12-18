import copy,json,os,re,runpy,unittest
from pathlib import Path
ROOT=Path(__file__).resolve().parents[3]
m=runpy.run_path(str(ROOT/'tools/preflight-power.py'))
class Preflight(unittest.TestCase):
 @classmethod
 def setUpClass(cls):
  kc=os.environ.get('BIGSURF_BOOT_KC')
  if not kc:
   raise unittest.SkipTest('set BIGSURF_BOOT_KC to the captured BootKernelExtensions.kc to run KC verification')
  cls.data=Path(kc).read_bytes()
  cls.profile=json.loads((ROOT/'kexts/BigSurfPower/kernel-profile.json').read_text())
 def test_valid(self): m['verify'](self.data,self.profile)
 def test_bad_hash(self):
  with self.assertRaises(ValueError):m['verify'](b'bad',self.profile)
 def test_uuid(self):
  p=copy.deepcopy(self.profile);p['uuid']='wrong'
  with self.assertRaises(ValueError):m['verify'](self.data,p)
 def test_missing_symbol(self):
  p=copy.deepcopy(self.profile);p['symbols'][0]['name']='_missing'
  with self.assertRaises(ValueError):m['verify'](self.data,p)
 def test_instruction(self):
  p=copy.deepcopy(self.profile);p['symbols'][0]['checks'][0]['bytes']='00'
  with self.assertRaises(ValueError):m['verify'](self.data,p)

class Header(unittest.TestCase):
 def records(self,profile):
  before=copy.deepcopy(profile)
  text=m['header'](profile)
  self.assertEqual(profile,before)
  self.assertNotIn('PackageOffset',text)
  self.assertNotIn('IdleOffset',text)
  for name,offset in profile['pin_layout'].items():
   self.assertIn(f'constexpr unsigned Pin{name} = {offset};',text)
  self.assertIn('enum Symbol : unsigned { '+', '.join(s['id'] for s in profile['symbols'])+', SymbolCount };',text)
  names=text.split('constexpr const char *SymbolNames[] = {\n',1)[1].split('};',1)[0]
  self.assertEqual(re.findall(r'"([^"]+)"',names),[s['name'] for s in profile['symbols']])
  body=text.split('constexpr Check Checks[] = {\n',1)[1].split('};',1)[0]
  records=[]
  for line in body.splitlines():
   match=re.fullmatch(r'    \{ (\w+), (\d+), (\d+), \{ (.*) \} \},',line)
   self.assertIsNotNone(match,line)
   symbol,offset,length,values=match.groups()
   data=bytes(int(value.strip(),16) for value in values.split(','))
   self.assertEqual(len(data),int(length))
   self.assertTrue(1<=int(length)<=64)
   records.append((symbol,int(offset),data))
  # Reassemble each original check from consecutive emitted records, without
  # using the generator's chunking algorithm as the expected-byte oracle.
  remaining=iter(records)
  for spec in profile['symbols']:
   for check in spec.get('checks',[]):
    expected=bytes.fromhex(check['bytes']);actual=b''
    while len(actual)<len(expected):
     symbol,offset,data=next(remaining)
     self.assertEqual(symbol,spec['id'])
     self.assertEqual(offset,check['offset']+len(actual))
     actual+=data
    self.assertEqual(actual,expected)
  self.assertEqual(list(remaining),[])
  return records
 def test_full_profile(self):
  profile=json.loads((ROOT/'kexts/BigSurfPower/kernel-profile.json').read_text())
  records=self.records(profile)
  self.assertEqual([(o,len(b)) for s,o,b in records if s=='IdleWrapper'],[(106,33),(407,64),(471,26),(753,6)])
  self.assertEqual([(o,len(b)) for s,o,b in records if s=='TimerResync'],[(68,42),(281,64),(345,43)])
 def test_boundaries(self):
  for length,lengths in [(1,[1]),(64,[64]),(65,[64,1]),(128,[64,64])]:
   with self.subTest(length=length):
    profile={'uuid':'test','kc_sha256':'test','pin_layout':{'Test':17},
             'symbols':[{'id':'Example','name':'_example','checks':[
              {'offset':23,'bytes':bytes(range(length)).hex()},
              {'offset':700,'bytes':'fe'}]}]}
    records=self.records(profile)
    self.assertEqual([len(b) for _,_,b in records],lengths+[1])
    self.assertEqual([o for _,o,_ in records],[23] + ([87] if length>64 else []) + [700])
 def test_empty_check_rejected(self):
  profile={'uuid':'test','kc_sha256':'test','pin_layout':{},
           'symbols':[{'id':'Example','name':'_example','checks':[{'offset':23,'bytes':''}]}]}
  before=copy.deepcopy(profile)
  with self.assertRaises(ValueError):m['header'](profile)
  self.assertEqual(profile,before)
unittest.main()
