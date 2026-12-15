#!/usr/bin/env python3
"""Execute the bridge's production decision policy, including failure/ownership paths."""
from pathlib import Path
import subprocess
import tempfile
import unittest
import importlib.util
import re

ROOT = Path(__file__).resolve().parents[1]


class ReduceTransparency(unittest.TestCase):
    def test_diagnostic_formats_fit_native_serial_records(self):
        source = (ROOT / 'darwin/userland/inject_reduce_transparency.m').read_text()
        formats = re.findall(r'say\("(rt(?:material2|filter2):[^"\n]+)"', source)
        self.assertEqual(len(formats), 2)
        code = r'''
#include <assert.h>
#include <stdio.h>
#include <string.h>
int main(void) {
 char text[512], name[256];memset(name,'X',sizeof(name)-1);name[255]=0;
 int n=snprintf(text,sizeof(text),@MATERIAL@,name,4u,3u,1,1,-1,-1,-1,name,8u);
 assert(n>0 && n<=255 && text[n-1]=='\n');
 n=snprintf(text,sizeof(text),@FILTER@,name,4u,3u,7u,1,name);
 assert(n>0 && n<=255 && text[n-1]=='\n');
}
'''.replace('@MATERIAL@', '"' + formats[0] + '"').replace('@FILTER@', '"' + formats[1] + '"')
        with tempfile.TemporaryDirectory(prefix='rt-format-', dir='/tmp') as tmp:
            c, exe = Path(tmp) / 'test.c', Path(tmp) / 'test'
            c.write_text(code)
            for flags in ([], ['-fsanitize=address,undefined', '-fno-sanitize-recover=all']):
                subprocess.run(['clang', '-Wall', '-Wextra', '-Werror', *flags,
                                str(c), '-o', str(exe)], check=True)
                subprocess.run([str(exe)], check=True)

    def test_log_evidence_is_strict_and_not_visual_proof(self):
        spec = importlib.util.spec_from_file_location('rt', ROOT / 'darwin/tools/reduce_transparency.py')
        rt = importlib.util.module_from_spec(spec)
        spec.loader.exec_module(rt)
        line = 'rtbridge: SpringBoard valid 1 saved 1 live 0 owned 0 foreign 0 action 1'
        result = rt.summarize_bridge(line + '\n[   3.124]: ' + line + '\n' +
                                     'rtbridge: SpringBoard after saved 1 live 1 override 1\n' +
                                     line + ' mixed garbage\n')
        self.assertEqual(len(result['states']), 1)
        self.assertEqual(len(result['other']), 1)
        self.assertTrue(result['saved_live_mismatch_observed'])
        self.assertTrue(result['override_followup_matches_saved'])
        self.assertFalse(result['visual_effect_proven'])
        self.assertFalse(result['performance_improvement_proven'])
        self.assertFalse(rt.summarize_bridge('prefix ' + line)['saved_live_mismatch_observed'])
        material = rt.summarize_bridge('rtmaterial: SpringBoard reduce 1 average 1 backdrop 1 recipe platformChromeLightReduceTransparency filters averageColor,colorMatrix\n')
        self.assertEqual(material['materials'][0]['filters'], ['averageColor', 'colorMatrix'])
        self.assertEqual(material['materials'][0]['reduced'], 1)
        self.assertFalse(material['visual_effect_proven'])
        diagnostic = ('rtmaterial2: SpringBoard epoch 2 sample 1 saved 0 live 0 reduce 0 average 0 backdrop 1 recipe chrome filters 2\n'
                      'rtfilter2: SpringBoard epoch 2 sample 1 index 0 clipped 0 type gaussianBlur\n'
                      'rtfilter2: SpringBoard epoch 2 sample 1 index 1 clipped 0 type colorMatrix\n')
        parsed = rt.summarize_bridge(diagnostic + diagnostic + diagnostic.splitlines()[0] + ' garbage\n')
        self.assertEqual(len(parsed['materials']), 1)
        self.assertEqual(parsed['materials'][0]['epoch'], 2)
        self.assertEqual([f['type'] for f in parsed['filters']], ['gaussianBlur', 'colorMatrix'])
        self.assertEqual(len(parsed['other']), 1)
        self.assertFalse(parsed['visual_effect_proven'])

    def test_exact_root_delta(self):
        spec = importlib.util.spec_from_file_location('rt', ROOT / 'darwin/tools/reduce_transparency.py')
        rt = importlib.util.module_from_spec(spec)
        spec.loader.exec_module(rt)
        original = b'/hakios/lib/libhakios-statusbar.dylib Preferences MobileSafari\n'
        changed = rt.injection_config(original)
        self.assertTrue(changed.startswith(original))
        self.assertIn(b'SpringBoard PosterBoard Preferences MobileSafari', changed)
        before = {rt.CONFIG: rt.sha(original), '/sbin/init': 'baseline'}
        after = {**before, rt.CONFIG: rt.sha(changed), rt.LIBRARY: rt.sha(b'library')}
        self.assertEqual(len(rt.verify_delta(before, after, original, changed, b'library')), 2)
        for bad in ({**after, '/sbin/init': 'changed'}, {**after, '/extra': 'bad'}, before):
            with self.assertRaises(AssertionError):
                rt.verify_delta(before, bad, original, changed, b'library')
        with self.assertRaises(AssertionError):
            rt.verify_delta(before, after, original, changed + b'extra', b'library')

    def test_decisions_normal_and_sanitized(self):
        code = r'''
#include <assert.h>
#include "reduce_transparency_policy.h"
#include "reduce_transparency_probe.h"
int main(void) {
 struct rt_probe_budget b={0};
 assert(!rt_probe_sample(&b));
 assert(!rt_probe_transition(&b,0,0,0));
 for(unsigned epoch=1;epoch<=4;epoch++) {
   bool value=(epoch&1)!=0;
   assert(rt_probe_transition(&b,1,value,value) && b.epoch==epoch);
   for(unsigned i=0;i<32;i++) assert(rt_probe_sample(&b));
   assert(!rt_probe_sample(&b));
   assert(!rt_probe_transition(&b,1,value,value));
   assert(!rt_probe_sample(&b));
 }
 assert(!rt_probe_transition(&b,1,1,1) && b.epoch==4);
 b=(struct rt_probe_budget){0};
 assert(rt_probe_transition(&b,1,0,0));
 assert(!rt_probe_transition(&b,1,0,1) && b.epoch==1 && b.live);
 assert(rt_probe_transition(&b,1,1,1) && b.epoch==2);
 b.summaries=3;assert(!rt_probe_sample(&b));
 for (int desired=0; desired<2; desired++) {
  assert(rt_decide(1,desired,desired,0,0,0)==RT_LEAVE);
  assert(rt_decide(1,desired,!desired,0,0,0)==RT_APPLY);
  assert(rt_decide(1,desired,desired,1,0,desired)==RT_LEAVE);
  assert(rt_decide(1,desired,!desired,1,0,!desired)==RT_APPLY);
  for (int native=0; native<2; native++) for (int owned=0; owned<2; owned++) {
   assert(rt_decide(0,desired,native,owned,0,0)==(owned?RT_RELEASE:RT_LEAVE));
   assert(rt_decide(1,desired,native,owned,1,0)==RT_LEAVE);
   assert(rt_decide(0,desired,native,owned,1,0)==RT_LEAVE);
  }
 }
 return 0;
}
'''
        with tempfile.TemporaryDirectory(prefix='rtbridge-', dir='/tmp') as tmp:
            source, binary = Path(tmp) / 'test.c', Path(tmp) / 'test'
            source.write_text(code)
            for flags in ([], ['-fsanitize=address,undefined', '-fno-omit-frame-pointer']):
                subprocess.run(['clang', '-std=c11', '-Wall', '-Wextra', '-Werror', *flags,
                                '-I', str(ROOT / 'darwin/userland'), str(source), '-o', str(binary)], check=True)
                subprocess.run([str(binary)], check=True)


if __name__ == '__main__':
    unittest.main()
