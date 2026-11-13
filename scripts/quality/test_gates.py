"""Tests of the gate scripts themselves. No GPU: ids_compare.py on synthetic dumps, reference.ps1 on a LuthShot that dies.

  python test_gates.py [suite ...] [--ids-only]

1. ids_compare.py: a lost depth tie is not a dropped instance, and nothing that uncovers other geometry passes as a tie.
2. reference.ps1 against a stub LuthShot whose every run exits 4 and writes nothing (a lost device): each suite must reach
   its end and report only VOID rows. A row that passes or fails there judges a measurement that never happened.
"""
import json
import os
import shutil
import subprocess
import sys
import tempfile

import numpy as np

HERE = os.path.dirname(os.path.abspath(__file__))
REPO = os.path.dirname(os.path.dirname(HERE))
failures = []


def check(name, got, want):
    ok = got == want
    print(('ok    ' if ok else 'FAIL  ') + name + ('' if ok else ': got %r, want %r' % (got, want)))
    if not ok:
        failures.append(name)


def ids_case(name, a, b, want):
    """a, b = (ids, depths or None); want = (dropped, tied, traded)."""
    with tempfile.TemporaryDirectory() as tmp:
        for side, (ids, depth) in (('a', a), ('b', b)):
            os.makedirs(os.path.join(tmp, side))
            for stem, arr, dtype in (('ids', ids, '<u4'), ('depth', depth, '<f4')):
                if arr is None:
                    continue
                arr = np.asarray(arr, dtype)
                with open(os.path.join(tmp, side, stem + '_000.bin'), 'wb') as f:
                    f.write(np.array(arr.shape[::-1], '<u4').tobytes() + arr.tobytes())
        out = subprocess.run([sys.executable, os.path.join(HERE, 'ids_compare.py'), os.path.join(tmp, 'a'),
                              os.path.join(tmp, 'b')], capture_output=True, text=True, check=True).stdout
    r = json.loads(out)
    check('ids_compare: ' + name, (r['droppedPixels'], r['tiedPixels'], r['tradedPixels']), want)


def test_ids():
    near, far = 0.5, 0.9
    flat = np.full((4, 4), near)
    ids = np.full((4, 4), 1)
    speck = ids.copy(); speck[1, 1] = 7                       # instance 7 owns a single pixel
    hole = flat.copy(); hole[1, 1] = far
    ids_case('identical frames', (speck, flat), (speck, flat), (0, 0, 0))
    ids_case('one-pixel instance loses a tie', (speck, flat), (ids, flat), (0, 1, 0))
    ids_case('one-pixel instance missing', (speck, flat), (ids, hole), (1, 0, 0))
    ids_case('one ulp of depth is not a tie', (speck, flat),
             (ids, np.where(speck == 7, np.nextafter(np.float32(near), np.float32(1)), flat)), (1, 0, 0))
    ids_case('no depth dump: counted as missing', (speck, None), (ids, None), (1, 0, 0))
    pair = speck.copy(); pair[1, 2] = 7                       # tied at one of its two pixels, uncovered at the other
    ids_case('partly tied instance is missing', (pair, flat), (ids, hole), (2, 0, 0))
    kept = pair.copy(); kept[1, 1] = 1                        # 7 loses one pixel and is still drawn at the other
    ids_case('trade between two drawn instances', (pair, flat), (kept, flat), (0, 0, 1))


SUITES = [a for a in sys.argv[1:] if not a.startswith('--')] or [
    'fixtures', 'display', 'signal', 'contracts', 'history', 'fog', 'glass', 'area', 'materials', 'links', 'cache', 'soak',
    'temporal', 'scenes', 'geometry']
STUB = 'public static class Stub { public static int Main(string[] a) { return 4; } }'


def test_reference():
    stub_root = os.path.join(REPO, 'bin', 'windows-x86_64', 'StubLost')
    exe_dir = os.path.join(stub_root, 'LuthShot')
    os.makedirs(exe_dir, exist_ok=True)
    exe = os.path.join(exe_dir, 'LuthShot.exe')
    ps = ['powershell', '-NoProfile', '-ExecutionPolicy', 'Bypass']
    with tempfile.TemporaryDirectory() as tmp:
        try:
            subprocess.run(ps + ['-Command', "Add-Type -TypeDefinition '%s' -OutputAssembly '%s' -OutputType ConsoleApplication"
                                 % (STUB, exe)], check=True)
            # A test project that exists is enough: the stub never opens it.
            project = os.path.join(tmp, 'Test.luthproj')
            open(project, 'w').close()
            for suite in SUITES:
                out = os.path.join(tmp, suite)
                run = subprocess.run(ps + ['-File', os.path.join(HERE, 'reference.ps1'), '-Suites', suite, '-Config', 'StubLost',
                                           '-TestProject', project, '-Out', out, '-DiSeeds', '1', '-SoakRuns', '1'],
                                     capture_output=True, text=True)
                result = os.path.join(out, 'reference.json')
                if not os.path.exists(result):
                    check('lost runs: %s reaches its end' % suite, (run.stderr.strip() or run.stdout.strip())[-600:], 'a result file')
                    continue
                rows = json.load(open(result, encoding='utf-8-sig'))
                rows = rows if isinstance(rows, list) else [rows]
                # The link gates are about the exit code itself, so there a dead run is a true failure.
                lost = ('VOID', 'FAIL') if suite == 'links' else ('VOID',)
                judged = ['%s | %s: %s' % (r['Case'], r['Metric'], r['Status']) for r in rows if not r['Status'].startswith(lost)]
                check('lost runs: %s, %d rows, none judged' % (suite, len(rows)), (len(rows) > 0, judged), (True, []))
                check('lost runs: %s exits 3' % suite, run.returncode, 3)
        finally:
            shutil.rmtree(stub_root, ignore_errors=True)


if __name__ == '__main__':
    test_ids()
    if '--ids-only' not in sys.argv:
        test_reference()
    print('%d failure(s)' % len(failures))
    sys.exit(1 if failures else 0)
