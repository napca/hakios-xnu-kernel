#!/usr/bin/env python3
"""Actual cache generator preserves metadata and faithfully serializes selected jobs."""
from pathlib import Path
import importlib.util
import plistlib
import tempfile

root = Path(__file__).resolve().parents[1]
spec = importlib.util.spec_from_file_location('mkjobcache', root/'userland/userland/mkjobcache.py')
module = importlib.util.module_from_spec(spec)
spec.loader.exec_module(module)
with tempfile.TemporaryDirectory(prefix='job-cache-', dir='/tmp') as tmp:
    p = Path(tmp)
    jobs = p/'jobs'
    jobs.mkdir()
    original = p/'stock.plist'
    stock = {'VersionNumber':1, 'LaunchDaemons':{'old':{'Label':'old'}},
             'AppExtensions':{'a':b'bytes'}, 'Symlinks':{'path':'target'},
             'SystemLibraryTreeState':{'x':12}, 'AppRemovalServices':{}}
    original.write_bytes(plistlib.dumps(stock, fmt=plistlib.FMT_BINARY))
    job = {'Label':'com.hakios.demo', 'ProgramArguments':['/hakios/sbin/init','/hakios/etc/rc.jobs'],
           'MachServices':{'com.test':True}, 'EnvironmentVariables':{'X':'Y'}}
    path = jobs/'demo.plist'
    path.write_bytes(plistlib.dumps(job))
    data = module.build_cache(original, jobs)
    result = plistlib.loads(data)
    assert data.startswith(b'bplist00')
    assert result['LaunchDaemons'] == {'/System/Library/LaunchDaemons/demo.plist':job}
    assert {k:v for k,v in result.items() if k!='LaunchDaemons'} == {k:v for k,v in stock.items() if k!='LaunchDaemons'}
    assert plistlib.loads(original.read_bytes()) == stock
    assert data == module.build_cache(original, jobs)
    for bad in ({}, {'Label':1}, {'Label':''}, []):
        path.write_bytes(plistlib.dumps(bad))
        try:
            module.build_cache(original,jobs)
        except ValueError:
            pass
        else:
            raise AssertionError('invalid label accepted')
    path.unlink()
    try:
        module.build_cache(original,jobs)
    except ValueError:
        pass
    else:
        raise AssertionError('empty cache accepted')
    path.write_bytes(plistlib.dumps(job))
    (jobs/'duplicate.plist').write_bytes(plistlib.dumps(job))
    try:
        module.build_cache(original,jobs)
    except ValueError:
        pass
    else:
        raise AssertionError('duplicate job accepted')
    job['_LimitLoadToVariant'] = 'IsDarwinOS'
    path.write_bytes(plistlib.dumps(job))
    other = dict(job)
    del other['_LimitLoadToVariant']
    other['_LimitLoadFromVariant'] = 'IsDarwinOS'
    (jobs/'duplicate.plist').write_bytes(plistlib.dumps(other))
    assert len(plistlib.loads(module.build_cache(original,jobs))['LaunchDaemons']) == 2
print('13 production job-cache generation/preservation/rejection cases passed')
