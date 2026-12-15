#!/usr/bin/env python3
"""Build/run production brightness bridge scenarios in strict host modes."""
import os
from pathlib import Path
import subprocess
import tempfile

root = Path(__file__).resolve().parents[1]
with tempfile.TemporaryDirectory(prefix='brightness-', dir='/tmp') as tmp:
    work = Path(tmp)
    for header in ('CoreFoundation/CoreFoundation.h', 'objc/message.h', 'objc/runtime.h',
                   'dispatch/dispatch.h', 'sys/sysctl.h', 'IOKit/IOKitLib.h'):
        p = work / header
        p.parent.mkdir(parents=True, exist_ok=True)
        p.touch()
    for sanitized in (False, True):
        binary = work / ('sanitized' if sanitized else 'normal')
        flags = ['-O1', '-fsanitize=address,undefined', '-fno-omit-frame-pointer',
                 '-fno-sanitize-recover=all'] if sanitized else ['-O2']
        subprocess.run([os.environ.get('CC', 'clang'), '-std=gnu11', '-Wall', '-Wextra', '-Werror',
                        '-Wno-multichar', '-pthread', *flags, '-I' + str(work),
                        str(root / 'workbench/brightness_slider_test.c'), '-o', str(binary), '-lm'], check=True)
        env = dict(os.environ, ASAN_OPTIONS='detect_leaks=1:halt_on_error=1', UBSAN_OPTIONS='halt_on_error=1')
        names = subprocess.check_output([binary], text=True, env=env).splitlines()
        # The constructor's diagnostics precede the scenario list.
        names = [n for n in names if n and ' ' not in n and ':' not in n]
        for name in names:
            subprocess.run([binary, name], env=env, check=True)
        print(f'brightness: {len(names)} scenarios PASS ({"strict ASan/UBSan" if sanitized else "normal"})', flush=True)
