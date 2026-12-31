"""The checks of test-crash-report.sh: every crash of host/crash/cpu.c is made,
its report is read, and symbolize.py is asked about it.

  check.py ROOT KERNEL DEBUG DIR SEED KEEP

DEBUG is the kernel's file with its symbols; DIR has the program `crash', the
list `nm' and `patches'.

Copyright (C) 2026 The LikeOS Project
"""
import glob
import os
import random
import re
import shutil
import subprocess
import sys

root, kernel, debug, out, seed, keep = sys.argv[1:7]
seed = int(seed)
random.seed(seed)
checks = failed = 0
ID = re.search(r'Build ID: ([0-9a-f]{40})', subprocess.run(
    ['readelf', '-nW', kernel], stdout=subprocess.PIPE, encoding='utf-8',
    env={**os.environ, 'LC_ALL': 'C'}).stdout)[1]
HEX = '[0-9a-f]'
PLACE = r'[\w.$]+\+0x' + HEX + '+/0x' + HEX + '+'


def ok(what, good, shown=''):
    global checks, failed
    checks += 1
    if not good:
        failed += 1
        print('FAIL: %s\n%s' % (what, shown))
    return good


class Run:
    """One crash: the kernel log, the terminal and the truth."""

    def __init__(self, name, files=(), number=seed):
        for f in ('log', 'tty', 'truth'):
            try:
                os.unlink(out + '/' + f)
            except OSError:
                pass
        p = subprocess.run(['setarch', '-R', out + '/crash', kernel,
                            out + '/nm', out + '/patches', out, str(number),
                            name, *files], stdout=subprocess.PIPE,
                           stderr=subprocess.STDOUT, encoding='utf-8')
        self.name = '%s (seed %d)' % (name, number)
        self.log = self.tty = ''
        self.truth = []
        if ok('%s runs' % self.name, not p.returncode,
              '%d %s' % (p.returncode, p.stdout)):
            self.log, self.tty, truth = (
                open('%s/%s' % (out, f), encoding='latin-1').read()
                for f in ('log', 'tty', 'truth'))
            self.truth = [l.split('\t') for l in truth.splitlines()]
        if keep:
            for f in ('log', 'tty', 'truth'):
                if os.path.exists(out + '/' + f):
                    shutil.copy(out + '/' + f, '%s/%s-%d.%s' % (
                        keep, name.replace(':', '-'), number, f))

    def get(self, what):
        return [t[1:] for t in self.truth if t[0] == what]

    def has(self, *want, text=None, no=()):
        """All of these patterns, in this order, each on a line."""
        text = self.log if text is None else text
        at = 0
        for w in want:
            m = re.compile(w, re.M).search(text, at)
            if not ok('%s: %s' % (self.name, w), m, text):
                return
            at = m.end()
        for n in no:
            ok('%s: no %s' % (self.name, n), not re.search(n, text, re.M),
               text)

    def ended(self, how, sent=None):
        ok('%s: ended %s' % (self.name, how), self.get('end') == [[how]],
           self.truth)
        ok('%s: the counters came back' % self.name,
           how == 'halted' or all(c[4] == '0' for c in self.get('cpu')),
           self.truth)


# ---- what symbolize.py says ------------------------------------------------

def addr2line(path, addresses):
    """[(function, file:line), ...] for each address, the innermost first"""
    text = subprocess.run(['addr2line', '-a', '-i', '-f', '-C', '-e', path],
                          input=''.join('0x%x\n' % a for a in addresses),
                          stdout=subprocess.PIPE, encoding='utf-8',
                          env={**os.environ, 'LC_ALL': 'C'}).stdout
    result = []
    for block in re.split(r'(?m)^0x[0-9a-f]{16}\n', text)[1:]:
        l = block.splitlines()
        result.append([(f, re.sub(r' \(discriminator.*', '', w))
                       for f, w in zip(l[::2], l[1::2])])
    return result


def after_calls(path):
    """The addresses behind the call instructions of the kernel"""
    p = subprocess.Popen(['objdump', '-d', '--no-show-raw-insn', path],
                         stdout=subprocess.PIPE, encoding='utf-8')
    after = False
    for line in p.stdout:
        at, tab, code = line.partition(':\t')
        if not tab:
            continue
        if after:
            yield int(at, 16)
        after = bool(re.match(r'(notrack |bnd )?call', code))
    p.wait()


def answers(log, *options):
    """(line of the log, the frames below it) and the end of the output"""
    p = subprocess.run([sys.executable, root + '/host/symbolize.py',
                        *options, '-'], input=log.encode('latin-1'),
                       stdout=subprocess.PIPE, stderr=subprocess.STDOUT,
                       env={**os.environ, 'LIKEOS_SYMBOLS': store})
    text, _, end = p.stdout.decode().partition('\n---- symbolize.py ----\n')
    known, blocks = set(log.splitlines()), []
    for line in text.splitlines():
        if line in known or not blocks:
            blocks.append((line, []))
        else:
            blocks[-1][1].append(line.strip().removeprefix('=> '))
    return blocks, end


def same(said, want):
    """Are these the frames addr2line has?"""
    want = [w for w in want if w != ('??', '??:0')]
    if len(said) < len(want):
        return False
    # With functions of the same name and size, this is one of them.
    for at in range(len(said) - len(want) + 1):
        if all(s.startswith(f) and
               (w.startswith('??') or
                re.search(re.escape(os.path.basename(w).replace(':?', '')
                                    .replace(':0', '')) + r'(?!\d)', s))
               for s, (f, w) in zip(said[at:], want)):
            return at == 0 and len(said) == len(want) or \
                'of this name and size' in said[0]
    return False


# ---- the kernel ------------------------------------------------------------

REGISTERS = [r'^RSP: 0010:' + HEX + '{16} EFLAGS: ' + HEX + '{8}$'] + [
    '^%s: %s{16} %s: %s{16} %s: %s{16}$' % (a, HEX, b, HEX, c, HEX)
    for a, b, c in (('RAX', 'RBX', 'RCX'), ('RDX', 'RSI', 'RDI'),
                    ('RBP', 'R8 ', 'R9 '), ('R10', 'R11', 'R12'),
                    ('R13', 'R14', 'R15'), ('CR2', 'CR3', 'CR4'))]
WHO = r'^CPU: 0 PID: 40 Comm: kworker Not tainted$'
OFFSET = r'^Kernel Offset: 0x%s from 0xffffffff80000000 \(relocation range: ' \
    r'0xffffffff80000000-0xffffffffbfffffff\)$'
BUILD = '^Build ID: %s$' % ID
TASKS = r'^  total=3 running=3 blocked=0$'
STOPPED = [r'^---\[ end Oops: .* ]---$', r'^System halted\.$']


def oops(r, title, rip, *trace, who=WHO, tasks=TASKS):
    offset = OFFSET % r.get('slide')[0][0]
    r.has(tasks, '^Oops: ' + title, *REGISTERS, who, '^RIP: 0008:' + rip + '$',
          '^Call Trace:$', *('^ ' + t + '$' for t in trace), offset, BUILD,
          *STOPPED, no=[r'\[<', 'fault in the report'])
    ok(r.name + ': the last line', r.log.endswith('\nSystem halted.\n'), r.log)
    ok(r.name + ': one report', r.log.count('\nOops: ') == 1, r.log)


def at(name):
    return re.escape(name) + r'\+0x' + HEX + '+/0x' + HEX + '+'


def kernel_tests():
    walk = [at('vfs_walk_begin'), at('vfs_mkdir'), at('task_trampoline')]
    r = Run('oops')
    r.ended('halted')
    oops(r, 'Stack-Segment Fault', walk[0], *walk)
    ok('oops: the others are stopped', r.get('sent') == [['1', '2']],
       r.truth)
    crashed = r

    r = Run('null')
    oops(r, 'Page Fault', '0x10', '0x10', at('task_trampoline'))
    r.has(r'^  Error code .*\[not-present \| read \| kernel-mode \| '
          r'insn-fetch\]$', r'^CR2: 0{14}10 ')
    r = Run('syscall')
    oops(r, 'Stack-Segment Fault', walk[0], *walk)
    r.has(r'^Syscall   : nr=17 ')
    r = Run('bug')
    r.ended('halted')
    bug = r'^kernel BUG at kernel/mm/rwsem\.c:\d+%s: sem == NULL$'
    oops(r, 'Invalid Opcode', at('mm_rwsem_init'), at('mm_rwsem_init'),
         at('task_trampoline'))
    r.has(r'cut here', bug % (' in ' + at('mm_rwsem_init')), '^Oops: ',
          WHO, bug % '', '^RIP: ')
    r = Run('panic')
    r.ended('halted')
    text = 'KERNEL PANIC: no root file system on sda2'
    r.has('^%s$' % text, WHO, '^Call Trace:$', '^ ' + at('panic') + '$',
          OFFSET % r.get('slide')[0][0], BUILD,
          r'^---\[ end %s ]---$' % text)
    ok('panic: the others are stopped', r.get('sent') == [['1', '2']],
       r.truth)

    # warnings go on, and do not say where the kernel is
    r = Run('warn')
    r.ended('returned')
    place = at('vm_register_shrinker')
    r.has('cut here', r'^WARNING: kernel/mm/vmscan\.c:\d+ at ' + place +
          r': !s \|\| !s->count \|\| !s->scan$', WHO, '^RIP: 0008:' + place,
          *REGISTERS, '^Call Trace:$', '^ ' + place + '$', BUILD,
          r'^---\[ end trace ]---$', no=['Kernel Offset', 'halted'])
    warned = r
    single = Run('warn-message')
    single.ended('returned')
    single.has('cut here', '^refcount_inc on zero', '^WARNING: ', WHO,
               BUILD, 'end trace')
    for w in warned, single:
        ok(w.name + ': the screen is drawn once', w.get('drawn') == [['1']],
           w.truth)

    # three processors at once: every report in one piece
    r = Run('warnings')
    r.ended('returned')
    ok('warnings: all came back', all(c[1] == 'returned'
                                      for c in r.get('cpu')), r.truth)
    plain = lambda t: re.sub('Not tainted|Tainted: W', 'T', re.sub(
        r'(?<=ID: )\d+', 'N', re.sub('(?<![0-9a-f])[0-9a-f]{16}', 'X',
                                     re.sub(r'CPU: \d', 'CPU', t))))
    ok('warnings: 120 of them', r.log.count('WARNING: ') == 120, r.log[:3000])
    full = r.log.count('cut here')
    ok('warnings: a few in full', 5 <= full <= 5 + 5 * int(
        r.get('took')[0][0]) // 500000 and full == r.log.count('end trace'),
       (full, r.truth))
    known = set(plain(single.log).splitlines())
    torn = [l for l in plain(r.log).splitlines() if l not in known]
    ok('warnings: every line in one piece', not torn, torn[:9])
    ok('warnings: the first one taints', r.log.count('Not tainted') == 1)

    # another processor's report that does not end holds up a warning only
    # for a moment, above all with interrupts off, and is not ended for it
    flags = lambda t: re.sub('EFLAGS: \\w+', '', t)
    for name, most in ('warn-held', 1000), ('warn-held-off', 30):
        for _ in range(12):             # (this computer has other work, too)
            r = Run(name)
            took = int(r.get('took')[0][0]) / 1000
            if took < most:
                break
        ok('%s: %d ms' % (name, took), took < most)
        ok(name + ': not ended', r.get('owner') == [['2']], r.truth)
        ok(name + ': whole', flags(plain(r.log)) == flags(
            plain(single.log)), r.log)

    # a crash in the middle of a warning is seen
    r = Run('warn-oops')
    r.ended('halted')
    r.has('^WARNING: ', '^Call Trace:$', '^Oops: General Protection',
          '^CPU: 0 PID: 40 Comm: kworker Tainted: W$',
          '^RIP: 0008:' + at('kstrlen'), OFFSET % r.get('slide')[0][0],
          *STOPPED)
    ok('warn-oops: on the screen', int(r.get('drawn')[0][0]) > 20, r.truth)

    # a damaged stack ends everything; what only looks like one does not, and
    # does not say where the kernel is
    r = Run('smash')
    r.ended('halted')
    r.has('^KERNEL STACK SMASH', '^RIP: +' + at('task_trampoline'),
          '^Call Trace:$', OFFSET % r.get('slide')[0][0], BUILD,
          '^SYSTEM HALTED$', no=['FALSE'])
    ok('smash: the others are stopped', r.get('sent') == [['1', '2']],
       r.truth)
    r = Run('smash-not')
    r.ended('exited')
    r.has('^KERNEL STACK SMASH', 'SCHEDULER RACE', '^Call Trace:$', BUILD,
          '^FALSE POSITIVE', no=['Kernel Offset', 'HALTED'])
    ok('smash-not: nobody is stopped', r.get('sent') == [['0', '0']], r.truth)

    r = Run('two')
    ok('two: all stopped', [c[1] for c in r.get('cpu')] == ['halted'] * 3,
       r.truth)
    ok('two: one report', r.log.count('\nOops: ') == 1 and
       r.log.count('end Oops') == 1, r.log)
    cpu = re.search('(?m)^CPU: ([0-2]) PID: 4', r.log)[1]
    oops(r, 'Stack-Segment Fault', walk[0], *walk, who='^CPU: %s PID: 4%s '
         'Comm: kworker Not tainted$' % (cpu, cpu))
    r = Run('mixed')
    ok('mixed: all stopped', [c[1] for c in r.get('cpu')] == ['halted'] * 3,
       r.truth)
    ok('mixed: an NMI was needed', r.get('sent') in (
        [['1', '1']], [['1', '2']]), r.truth)
    oops(r, 'Stack-Segment Fault', walk[0], *walk)

    # a crash in the report
    line = r'^\[oops: a fault in the report itself, CPU 0, INT 13 at %s -- ' \
        r'halting]$' % at('kstrlen')
    r = Run('again')
    r.ended('halted')
    r.has('^Oops: Stack-Segment', line, no=['^Call Trace', '^RIP'])
    ok('again: short', r.log.endswith('halting]\n'), r.log)
    r = Run('again-and-again')
    r.ended('halted')
    ok('again and again: ends', int(r.get('cpu')[0][2]) <= 4, r.truth)
    r = Run('panic-again')
    r.ended('halted')
    r.has('^KERNEL PANIC: first$', line)
    r = Run('tasks')
    r.ended('halted')
    oops(r, 'Stack-Segment Fault', walk[0], *walk,
         tasks=r'^  \(the list cannot be read any further\)$')

    r = Run('early')
    r.ended('halted')
    oops(r, 'Stack-Segment Fault', walk[0], *walk[:2],
         who='^CPU: 0, no task, Not tainted$')
    r = Run('overflow')
    r.ended('halted')
    oops(r, 'Double Fault', at('vfs_open_mode'), r'\(stack overflow\)',
         at('vfs_open_mode'))
    r = Run('nmi')
    r.ended('halted')
    oops(r, 'General Protection Fault', at('kstrlen'), at('kstrlen'),
         at('exception_handler_body'), at('exception_handler'),
         at('isr_ist_stub'), at('console_unlock_irqrestore'),
         at('kvprintf_log'), at('kprintf'), at('sched_print_tasks'),
         at('task_trampoline'))

    r = Run('last-call')
    r.has(r'^Call Trace:$', r'^ vfs_mkdir\+0x0/', r'^ [\w.]+\+(0x%s+)/\1$' % HEX)

    r = Run('damaged')
    n = r.log.count('Call Trace:\n')
    ok('damaged: 400 traces', n == 400 and r.get('damaged') == [['400']],
       (n, r.truth))
    longest = max(len(t.splitlines()) for t in r.log.split('Call Trace:\n'))
    ok('damaged: none too long', longest <= 64 + 16 + 2, longest)
    strange = [l for l in r.log.splitlines() if not re.fullmatch(
        r'Call Trace:| \(stack overflow\)| \.\.\.| (\? )?(%s|0x[0-9a-f]+)' %
        PLACE, l)]
    ok('damaged: only what belongs there', not strange, strange[:9])

    # functions, files, lines and what was inlined, at three places
    trips = [Run('roundtrip', number=seed + n) for n in range(3)]
    places = [int(k[0], 16) for r in trips for k in r.get('kernel')]
    rip = int(crashed.get('cpu')[0][3], 16)
    # A return address stands for the call before it, any other for itself:
    # if the file with the code is there, symbolize.py looks which it is.
    if build_id(root + '/build/kernel.elf') == ID:
        calls = set(after_calls(root + '/build/kernel.elf'))
        places_at = [p - (p in calls) for p in places]
    else:
        places_at = [p - 1 for p in places]
    want = addr2line(debug, places_at + [rip])
    # one log with all of it, for each kernel file is read only once
    blocks, end = answers(''.join(r.log for r in trips) + warned.log +
                          crashed.log, '-k', debug)
    said = [b for line, b in blocks if re.match('RIP: .*vfs_|---.*end Oops',
                                                line) or
            line.startswith(' vfs_walk_begin')][-3:]
    ok('oops: symbolize.py knows the place, three times',
       len(said) == 3 and all(same(s, want[-1]) for s in said),
       (said, want[-1]))
    ok('oops: certain', 'certain: ' in end and 'NOT CERTAIN' not in end, end)
    if shutil.which('gdb'):
        slide = int(crashed.get('slide')[0][0], 16)
        with open(out + '/for-gdb', 'w') as f:
            f.write(crashed.log)
        text = subprocess.run(
            ['sh', root + '/host/gdb-likeos.sh', 'kernel', out + '/for-gdb',
             '--', '-batch', '-nx', '-ex', 'info line *0x%x' % (
                 rip + slide & (1 << 64) - 1)], stdout=subprocess.PIPE,
            stderr=subprocess.STDOUT, encoding='utf-8',
            env={**os.environ, 'LC_ALL': 'C', 'LIKEOS_KERNEL': kernel,
                 'LIKEOS_SYMBOLS': kernel_store}).stdout
        source, number = want[-1][0][1].rsplit(':', 1)
        ok('oops: gdb-likeos.sh with the log knows the line',
           re.search(r'Line %s of ".*%s"' % (
               number, re.escape(os.path.basename(source))), text), text)
    line = re.search(r'WARNING: (\S+) at', warned.log)[1]
    said = [b for l, b in blocks if l.startswith('WARNING') or
            re.match('RIP: .*vm_reg', l)]
    ok('warn: symbolize.py has the line of the check',
       len(said) == 2 and all(line in s[-1] for s in said), said)
    blocks = [b for b in blocks if '+0x' in b[0]][:len(places)]
    ok('round trip: a line for each', len(blocks) == len(places) == 1200,
       (len(blocks), len(places)))
    # The bytes before a place can look like a call that none is.
    before = addr2line(debug, [p - 1 for p in places])
    good = looks = 0
    for (line, said), place, w, b in zip(blocks, places, want, before):
        if not same(said, w) and same(said, b):
            looks += 1
            continue
        good += ok('round trip: %x' % place, same(said, w),
                   '%s\n%s\n%s' % (line, said, w))
    ok('round trip: few of those', looks <= len(places) // 100, looks)
    print('  %d random places of the kernel are what addr2line says' % good)


# ---- programs --------------------------------------------------------------

def build_id(path):
    m = re.search(r'Build ID: ([0-9a-f]+)', subprocess.run(
        ['readelf', '-nW', path], stdout=subprocess.PIPE, encoding='utf-8',
        env={**os.environ, 'LC_ALL': 'C'}).stdout)
    return m and m[1]


def debug_file(path):
    i = build_id(path)
    if not i:
        return None
    p = '%s/.build-id/%s/%s.debug' % (store, i[:2], i[2:])
    if not os.path.exists(p):
        return None
    sections = subprocess.run(['readelf', '-SW', p], stdout=subprocess.PIPE,
                              encoding='utf-8').stdout
    return p if '.debug_info' in sections else None


def find_programs(n):
    """Files of the image whose debug files are here."""
    staging = root + '/build/ext4_staging'
    found = {}
    names = [p for d in ('usr/bin', 'bin', 'lib', 'usr/libexec')
             for p in sorted(glob.glob('%s/%s/*' % (staging, d)))
             if os.path.isfile(p) and not os.path.islink(p) and
             16384 < os.path.getsize(p) < 3 << 20]
    random.shuffle(names)
    for p in names:
        if len(found) == n:
            break
        d = debug_file(p)
        if d:
            found[p[len(staging):]] = p, d
    return found


NUMBER = re.compile(r'(?<![0-9a-zA-Z_])(?:0x)?([0-9a-f]{7,16})(?![0-9a-zA-Z_])')


def no_kernel(r):
    """Nothing on the terminal says where the kernel is."""
    regions = [(int(a, 16), int(b, 16)) for a, b in r.get('region')]
    bad = [m[0] for m in NUMBER.finditer(r.tty)
           if any(a <= int(m[1], 16) < b for a, b in regions)]
    ok(r.name + ': no kernel address on the terminal',
       not bad and not re.search(PLACE, r.tty), (bad, r.tty))


# (the kernel under test may have a store of its own)
store = root + '/symbols'
kernel_store = os.environ.get('LIKEOS_SYMBOLS', store)


def user_tests():
    programs = find_programs(5)
    if len(programs) < 3:
        print('SKIP: no programs with debug files in build/ext4_staging')
        return
    files = ['%s=%s' % (n, p) for n, (p, _) in programs.items()]
    debug_of = {n: d for n, (_, d) in programs.items()}
    ids = {n: build_id(p) for n, (p, _) in programs.items()}
    good = 0
    for i, name in enumerate((
            'user', 'user-gp', 'user-lib', 'user-thread', 'user-locked',
            'user-absent', 'user-absent-locked', 'user-console', 'user')):
        r = Run(name, files, seed + i)
        if not r.truth:
            continue
        r.ended('exited')
        text = r.log if 'console' in name else r.tty
        value = dict(r.get('value'))
        rip, = r.get('rip')
        chain = r.get('chain')
        base = os.path.basename
        absent = 'absent' in name

        def place(t, digits=12):
            i = ids[t[0]][:digits]
            return r'%s\+0x%s \(build ID %s\)' % (
                re.escape(base(t[0])), t[3],
                '(%s|unknown)' % i if absent else i)
        r.has('^USERSPACE CRASH$', '^Loaded files', '^Process:   crasher$',
              r'^PID:       40   Thread: %s ' % (
                  '41' if 'thread' in name else '40'),
              '^Signal:    SIGSEGV$', '^Access:',
              r'^RIP:       %s  %s$' % (value['rip'], place(rip)),
              r'^RSP:       %s  \[stack\] ' % value['sp'],
              '^Probable call chain',
              *(r'^  %016x  %s$' % (int(t[2], 16) + int(t[3], 16), place(t))
                for t in chain),
              r'^crasher\[40]: .* ip %s sp %s error .* in %s\[%s,' % (
                  value['rip'], value['sp'], re.escape(base(rip[0])[:48]),
                  rip[3]), text=text)
        lines = text[text.index('Probable'):].splitlines()[1:-1]
        ok(r.name + ': only return addresses in the chain',
           len(lines) == len(chain), (lines, chain))
        never = [n for n, in r.get('never') if n in ''.join(lines)]
        ok(r.name + ': nothing behind no call', not never, never)
        # every address of the crash is in a file of the list
        list_of = {m[2]: m for m in re.finditer(
            r'(?m)^  (\w{16}-\w{16}) (\S+) \(load bias 0x(\w+), build ID '
            r'(\w+)\)$', text)}
        for t in chain + [rip]:
            m = list_of.get(t[0])
            ok('%s: %s in the list' % (r.name, t[0]),
               m and m[3] == t[2] and (m[4] == ids[t[0]] or
                                       absent and m[4] == 'unknown'), text)
        # the log has it all, and what the terminal must not have
        if 'console' not in name:
            no_kernel(r)
            missing = [l for l in r.tty.splitlines() if l not in r.log]
            ok(r.name + ': all of it in the log', not missing, missing)
            r.has('^kernel GS: ')
        for n in programs:
            ok('%s: %s is in the log' % (r.name, n), n + ' (load' in r.log,
               r.log)
        r.has(r'\[vdso] \(load bias 0x\w+, build ID \w{40}\)$')
        # and symbolize.py
        blocks, end = answers(text)
        blocks = [b for b in blocks if '+0x' in b[0] or 'segfault' in b[0] or
                  ': trap ' in b[0]]
        want = [rip] + chain + [rip]
        blocks = [b for b in blocks if not b[0].startswith('Fault VA')]
        if not ok(r.name + ': a line for each', len(blocks) == len(want),
                  '\n'.join(b[0] for b in blocks)):
            continue
        for k, ((line, said), t) in enumerate(zip(blocks, want)):
            exact = k in (0, len(want) - 1)
            if absent and 'unknown' in line and not said:
                continue
            w, = addr2line(debug_of[t[0]], [int(t[3], 16) - (not exact)])
            w = [x for x in w if x != ('??', '??:0')]
            if not w:
                continue
            said = [s.replace('  (not certain, see below)', '') for s in said]
            good += ok('%s: %s' % (r.name, line), same(said, w), (said, w))
        ok(r.name + ': certain', absent or 'NOT CERTAIN' not in end, end)
    print('  %d places of programs are what addr2line says' % good)

    # a library whose header leads to the kernel's build ID
    libs = [f for f in files if '.so' in f.split('=')[0]] or files
    some = [f for f in files if f not in libs][:1] + libs[:2]
    r = Run('user-attack', some)
    r.ended('exited')
    led = r.get('led')[0][0]
    for text in r.tty, r.log:
        r.has(r' %s \(load bias 0x\w+, build ID unknown\)$' % re.escape(led),
              text=text)
    ok('user-attack: not the kernel\'s ID', ID[:12] not in r.tty, r.tty)
    no_kernel(r)

    # A program may ask for any address of the kernel's half: with memory
    # there or without, the answer is the same.
    for name in 'user-kernel', 'user-kernel-rip':
        there, none = Run(name, some), Run(name + '-none', some)
        said = []
        for r in there, none:
            r.ended('exited')
            cr2 = dict(r.get('value'))['cr2']
            r.has('^Fault VA: +%s  not mapped$' % cr2,
                  '^crasher.*segfault at %s ip' % cr2, text=r.tty,
                  no=['secret', 'vfs_mkdir'])
            said.append(r.tty.replace(cr2, 'X'))
        ok(name + ': the same with and without memory there',
           said[0] == said[1], '\n'.join(said))

    # very many mappings, and one crash after the other
    r = Run('user-many', some)
    r.ended('exited')
    more = re.search(r'(?m)^  \.\.\. and (\d+) more$', r.log)
    listed = r.log.count(' (load bias 0x')
    ok('user-many: not all of them', more and
       200 <= listed <= 200 + 26 and
       1500 <= listed + int(more[1]) <= 1500 + 26, (listed, more))
    r = Run('user-often', some)
    r.ended('exited')
    ok('user-often: three in the log, all on the terminal',
       r.log.count('USERSPACE CRASH') == 3 and
       r.tty.count('USERSPACE CRASH') == 5, r.log)

    # a program with rights its user has not
    r, same_one = Run('user-private', some), Run('user', some)
    r.ended('exited')
    ok('user-private: one line', re.fullmatch(
        r'crasher\[40]: ended by SIGSEGV; it has rights .*\n', r.tty), r.tty)
    ok('user-private: all of it in the log', r.log == same_one.log, r.log)

    # whatever is broken, a report comes, and comes to its end
    for i in range(40):
        r = Run('user-broken', files[:3], seed + 100 + i)
        r.ended('exited')
        r.has('^USERSPACE CRASH$', '^Process: ', '^RIP: ', '^Probable',
              r'^crasher\[40]: ', text=r.tty)
        no_kernel(r)
        ok(r.name + ': no fault in the report',
           r.get('cpu')[0][2] == '1' and 'Oops' not in r.log, r.log)
    r = Run('user-tables', files[:3])
    r.ended('exited')
    ok('user-tables: no fault in the report', r.get('cpu')[0][2] == '1' and
       'Oops' not in r.log, r.log)
    r.has(r'^  PD\[0]   = 000ffffffffff005 present$', no=[r'  PT\['])
    r = Run('user-sp', files[:3])
    r.ended('exited')
    r.has('^RSP: .*  not mapped$', r'^  \(none found\)$', text=r.tty)


def readers():
    """What programs read: no address of the kernel, for nobody but root, and
    for root only where the rules say so."""
    lib = '/lib/likeos/libc.so'
    files = ['%s=%s' % (lib, f) for f in glob.glob(
        root + '/build/ext4_staging/lib/**/libc.so*', recursive=True)
        if os.path.isfile(f)][:1]
    r = Run('readers', files)
    if not r.truth:
        return
    ok('readers: no fault', r.get('cpu')[0][2] == '0' and 'Oops' not in r.log,
       r.log)
    for what, got, want in r.get('rule'):
        ok('%s: %s instead of %s' % (what, got, want), got == want)
    regions = [(int(a, 16), int(b, 16)) for a, b in r.get('region')]
    image = regions[0]
    # where the image lies in physical memory (world.h)
    regions.append((32 << 20, (32 << 20) + image[1] - image[0]))

    def told(numbers):
        """Those that are a place of the kernel, or would be on LikeOS."""
        return [hex(v) for v in numbers
                if any(a <= v < b for a, b in regions) or
                0xffff800000000000 <= v < 0xfffffffffffff000]

    seen = {}
    for path, who, mode, why, text in r.get('file'):
        seen.setdefault(who, set()).add(path)
        # (the image is below 4 GB here, so its addresses have 8 digits)
        numbers = [int(m[1] or m[2], 16) for m in re.finditer(
            r'(?<![\w.])(?:0x([0-9a-f]{6,16})|([0-9a-f]{8,16}))(?![\w.])',
            text.replace('\\n', ' ').replace('\\t', ' '), re.I)]
        numbers += [int(m[0]) for m in re.finditer(
            r'(?<![\w.])[0-9]{12,20}(?![\w.])',
            text.replace('\\n', ' ').replace('\\t', ' '))]
        ok('%s tells %s where the kernel is: %s' % (path, who, told(numbers)),
           not told(numbers), text)
    for who in 'user', 'root':
        ok('readers: files of all kinds', {
            '/proc/stat', '/proc/meminfo', '/proc/41/stat', '/proc/41/wchan',
            '/proc/41/maps', '/proc/sys/kernel/kptr_restrict',
        } <= seen[who], seen[who])

    sleeps = int(r.get('sleeps')[0][0], 16)
    for who, level, count, words in r.get('processes'):
        shown = who == 'root' and level != '2'
        name = 'the list of processes for %s, kptr_restrict %s' % (who, level)
        ok(name + ': two and more', int(count) >= 2, count)
        found = told(int(w, 16) for w in words.split())
        ok('%s: %s' % (name, found), found == [hex(sleeps)] * shown)


if __name__ == '__main__':
    kernel_tests()
    readers()
    user_tests()
    print('test-crash-report: %d checks, %d failed' % (checks, failed))
    sys.exit(failed != 0)
