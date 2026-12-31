#!/usr/bin/env python3
"""The object files of the kernel in a build directory, one per line.

They are not listed anywhere outside of the Makefile.  Those the compiler
made have a .d file that begins with the source; those from the assembler and
the few generated ones are known by name.

Copyright (C) 2026 The LikeOS Project
"""

import glob
import os
import re
import sys

build = sys.argv[1]
found = []
for dep in sorted(glob.glob(build + '/**/*.d', recursive=True)):
    obj = dep[:-2] + '.o'
    if not os.path.exists(obj):
        continue
    with open(dep) as f:
        m = re.match(r'\s*\S+\s*:\s*(\S+)', f.read().replace('\\\n', ' '))
    if m and re.search(r'(^|/)kernel/', m.group(1)):
        found.append(obj)
for src in sorted(glob.glob('kernel/**/*.asm', recursive=True) +
                  glob.glob('kernel/**/*.S', recursive=True)):
    found.append('%s/%s.o' % (build, os.path.splitext(os.path.basename(src))[0]))
found += [build + '/efi_loadopt.o', build + '/ke_vdso_blob.o',
          build + '/w/kernel/net/wireless/regdb_data.o']
for obj in dict.fromkeys(found):
    if os.path.exists(obj):
        print(obj)
