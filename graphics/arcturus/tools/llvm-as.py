#!/usr/bin/env python3
"""Select host test-bitcode tooling compatible with the retained Mesa AIR reader.

LLVM 23 adds MODULE_CODE_GUIDLIST, which Mesa 25.0.7's AIR reader rejects.
Do not alter the production reader or regenerate expected shaders to hide that.
"""
import argparse
import os
from pathlib import Path
import re
import shlex
import shutil
import subprocess
import sys
import tempfile


def select(request):
    candidates = ([shlex.split(request)] if request != 'auto' else
                  [[name] for name in ('llvm-as-21', '/usr/lib/llvm21/bin/llvm-as',
                                       '/usr/lib/llvm-21/bin/llvm-as', 'llvm-as')])
    rejected = []
    for command in candidates:
        if not command:
            raise ValueError('LLVM_AS must not be empty')
        executable = shutil.which(command[0])
        if not executable:
            continue
        command = [executable, *command[1:]]
        version = subprocess.run([*command, '--version'], capture_output=True, text=True, check=True).stdout
        match = re.search(r'LLVM version\s+(\d+)', version)
        if match and int(match[1]) == 21:
            return command, version.strip()
        rejected.append(executable)
    raise ValueError('no qualified llvm-as (LLVM 21); install LLVM 21 or set LLVM_AS to it'
                     + (f'; rejected: {", ".join(rejected)}' if rejected else ''))


def main():
    parser = argparse.ArgumentParser(description=__doc__)
    parser.add_argument('--tool', default='auto')
    parser.add_argument('--identity', action='store_true')
    parser.add_argument('--output')
    parser.add_argument('source', nargs='?')
    args = parser.parse_args()
    command, version = select(args.tool)
    if args.identity:
        print(shlex.join(command))
        print(version)
    else:
        if not args.source or not args.output:
            parser.error('source and --output are required')
        output = Path(args.output)
        fd, temporary = tempfile.mkstemp(prefix=output.name + '.', dir=output.parent)
        os.close(fd)
        try:
            subprocess.run([*command, '-o', temporary, args.source], check=True)
            os.replace(temporary, output)
        finally:
            if os.path.exists(temporary):
                os.unlink(temporary)


if __name__ == '__main__':
    try:
        main()
    except (ValueError, subprocess.CalledProcessError) as error:
        sys.exit(f'host AIR bitcode: {error}')
