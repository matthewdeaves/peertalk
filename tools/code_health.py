#!/usr/bin/env python3
"""Keeps an eye on complexity, long functions, duplication and dead code.

Usage: python3 tools/code_health.py [--update] [--report]     (needs lizard)

A function may not pass the limits below. Those that already did are listed
with their size in tools/code_health.txt; they may shrink but not grow, and a
new one fails. --update rewrites the list and refuses to let it get worse:
raising a number or adding a line is an edit by hand, with a reason in the
commit. --report prints the worst functions and always succeeds.

The tests are held to the same sizes and, on their own, to the same share of
duplication. A few test programs were over the sizes already: they are listed
too, and named in the output. src and include have nothing on the list.

Dead code: a function that nothing else in the sources names (a test alone
does not count). It looks at the text, not one build, so code used on a single platform counts as
used. Functions in the public headers (PUBLIC) are the library's API.
"""
import collections
import os
import re
import subprocess
import sys

import lizard

CCN, LINES, PARAMS = 15, 80, 7      # branches + 1, code lines, parameters
DUPLICATE_PERCENT = 2.0
SOURCES = ['src', 'include']
TESTS = ['tests']                  # sizes and duplication, not dead code
PUBLIC = ['include/peertalk.h']      # headers whose functions are the API

# Named by nothing in the sources, and wanted all the same.
KEPT = {
    '__SLM11ConstructorDispatch', '__SLM11DestructorDispatch',
    '__SLM11ExtblDispatch', '__SLM11VTableDispatch', '__dl__FPv',
                            # ot_slm_stubs.c: the linker asks for these
}

ROOT = os.path.dirname(os.path.dirname(os.path.abspath(__file__)))
LIST = os.path.join(ROOT, 'tools', 'code_health.txt')


def files(folders, ends):
    for folder in folders:
        for base, _, names in os.walk(os.path.join(ROOT, folder)):
            for name in sorted(names):
                if name.endswith(ends):
                    yield os.path.join(base, name)


def words(path):
    with open(path, encoding='utf-8', errors='replace') as f:
        text = f.read()
    text = re.sub(r'/\*.*?\*/|//[^\n]*', ' ', text, flags=re.S)
    return re.sub(r'"(\\.|[^"\\\n])*"', ' ', text)


def read_list():
    known = {}
    if os.path.exists(LIST):
        with open(LIST, encoding='utf-8') as f:
            for line in f:
                if line.strip() and not line.startswith('#'):
                    key, ccn, lines, params = line.split()
                    known[key] = (int(ccn), int(lines), int(params))
    return known


def measure(paths):
    found = {}
    for info in lizard.analyze_files(paths):
        path = os.path.relpath(info.filename, ROOT)
        for fn in info.function_list:
            key = path + ':' + fn.name
            size = (fn.cyclomatic_complexity, fn.nloc, fn.parameter_count)
            found[key] = max(found.get(key, (0, 0, 0)), size)
    return found


def dead(found, paths):
    seen = collections.Counter()
    for path in paths:
        text = words(path)
        if path.endswith('.h'):     # of a header only its macros use things
            text = ' '.join(re.findall(r'^\s*#\s*define(?:.*\\\n)*.*', text,
                                       flags=re.M))
        seen.update(re.findall(r'\w+', text))
    api = set()
    for header in PUBLIC:
        api.update(re.findall(r'\w+', words(os.path.join(ROOT, header))))
    api.add('main')
    names = {key: key.split(':')[1] for key in found}
    return sorted(key for key, name in names.items()
                  if seen[name] < 2 and name not in api | KEPT)


def duplicated(paths):
    out = subprocess.run([sys.executable, '-m', 'lizard', '-Eduplicate']
                         + paths, capture_output=True, text=True).stdout
    return (float(re.search(r'Total duplicate rate: ([\d.]+)%', out).group(1)),
            re.findall(r'^\S+:\d+ ~ \d+$', out, flags=re.M))


def main():
    paths = list(files(SOURCES, ('.c', '.h')))
    tests = list(files(TESTS, ('.c', '.h')))
    found = measure(paths)
    sizes = dict(found, **measure(tests))
    known = read_list()
    first = not os.path.exists(LIST) and '--update' in sys.argv
    limits = (CCN, LINES, PARAMS)
    over = {k: v for k, v in sizes.items()
            if any(a > b for a, b in zip(v, limits))}
    if '--report' in sys.argv:
        for key, size in sorted(over.items(), key=lambda x: x[1])[::-1]:
            print('%3d %4d lines %2d parameters  %s' % (size + (key,)))
        return 0

    bad = []
    for key, size in sorted(over.items()):
        allowed = [max(a, b) for a, b in zip(known.get(key, limits), limits)]
        for what, now, most in zip(('complexity', 'lines', 'parameters'),
                                   size, allowed):
            if now > most and not first:
                bad.append('%s: %s %d, at most %d' % (key, what, now, most))
    bad += ['%s: nothing uses it' % key for key in dead(found, paths)]
    shares = []
    for what, group in (('', paths), (' in tests', tests)):
        percent, blocks = duplicated(group)
        shares.append(percent)
        if percent > DUPLICATE_PERCENT:
            bad.append('duplicated code%s %.1f%%, at most %.1f%%'
                       % (what, percent, DUPLICATE_PERCENT))
            bad += ['  ' + block for block in blocks]
    if bad:
        print('\n'.join(bad))
        print('code health: FAILED')
        return 1

    if '--update' in sys.argv:
        with open(LIST, 'w', encoding='utf-8') as f:
            f.write('# Functions over the limits in tools/code_health.py: '
                    'complexity, lines, parameters.\n'
                    '# May shrink, not grow. Rewrite with --update.\n')
            for key in sorted(over):
                f.write('%s %d %d %d\n' % ((key,) + over[key]))
    elif any(known.get(k) != over.get(k) for k in known):
        print('code health: ok, and better than the list: run --update')
        return 0
    for key in sorted(over):
        print('over the limits, as listed: ' + key)
    print('code health: ok (%d functions, %d over the limits, %.1f%% '
          'duplicated, %.1f%% in tests)'
          % ((len(sizes), len(over)) + tuple(shares)))
    return 0


if __name__ == '__main__':
    sys.exit(main())
