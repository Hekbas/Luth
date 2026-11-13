"""Tests of the gate scripts themselves. No GPU: synthetic dumps, and stubs in place of LuthShot.

  python test_gates.py [suite ...] [--quick]        --quick skips the reference.ps1 suites

1. ids_compare.py: a lost depth tie is not a dropped instance, and nothing that uncovers other geometry passes as a tie.
2. reference.ps1 against a stub LuthShot whose every run exits 4 and writes nothing (a lost device): each suite must reach
   its end and report only VOID rows. A row that passes or fails there judges a measurement that never happened.
3. parity_ab.ps1 against stubs that write known images: equal, one pixel off, different, off in one run only, and dead.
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
PS = ['powershell', '-NoProfile', '-ExecutionPolicy', 'Bypass']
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
# Writes the images listed beside the exe in turn: "<value> <value of pixel 0>" per run, or "die".
PARITY_STUB = r"""using System; using System.IO;
public static class Stub { public static int Main(string[] a) {
  string dir = AppDomain.CurrentDomain.BaseDirectory, n = dir + "n.txt";
  int k = File.Exists(n) ? int.Parse(File.ReadAllText(n)) : 0; File.WriteAllText(n, (k + 1).ToString());
  string[] runs = File.ReadAllLines(dir + "runs.txt"); string r = runs[k % runs.Length];
  if (r == "die") return 4;
  var v = Array.ConvertAll(r.Split((char)32), s => float.Parse(s, System.Globalization.CultureInfo.InvariantCulture));
  using (var w = new BinaryWriter(File.Create(a[Array.IndexOf(a, "--hdr") + 1]))) {
    w.Write(System.Text.Encoding.ASCII.GetBytes("PF\n64 64\n-1.0\n"));
    for (int i = 0; i < 64 * 64 * 3; i++) w.Write(i < 3 ? v[1] : v[0]);
  } return 0; } }"""


def compile_stub(source, exe):
    os.makedirs(os.path.dirname(exe), exist_ok=True)
    with tempfile.TemporaryDirectory() as tmp:
        cs = os.path.join(tmp, 'stub.cs')
        open(cs, 'w').write(source)
        subprocess.run(PS + ['-Command', "Add-Type -Path '%s' -OutputAssembly '%s' -OutputType ConsoleApplication" % (cs, exe)],
                       check=True)


def test_parity():
    cases = [('same image', ['1 1'], ['1 1'], 0, 'equal'),
             ('one pixel off by rounding', ['1 1'], ['1 1.0005'], 0, 'equal'),
             ('another image', ['1 1'], ['1.1 1.1'], 1, 'DIFFERS'),
             ('one new run of two off', ['1 1'], ['1.1 1.1', '1 1'], 0, 'equal, but 1 of 2 runs off: repeat with more -NewRuns'),
             ('base in two states', ['1 1', '1.1 1.1'], ['1.1 1.1'], 0, 'equal'),
             ('a run dies', ['1 1'], ['die'], 3, 'VOID(exit 4)')]
    with tempfile.TemporaryDirectory() as tmp:
        roots = [os.path.join(tmp, r) for r in ('base', 'new')]
        dirs = [os.path.join(r, 'bin', 'windows-x86_64', 'Release', 'LuthShot') for r in roots]
        for d in dirs:
            compile_stub(PARITY_STUB, os.path.join(d, 'LuthShot.exe'))
        project = os.path.join(tmp, 'Test.luthproj')
        open(project, 'w').close()
        for name, base, new, code, verdict in cases:
            for d, runs in zip(dirs, (base, new)):
                open(os.path.join(d, 'runs.txt'), 'w').write('\n'.join(runs))
                if os.path.exists(os.path.join(d, 'n.txt')):
                    os.remove(os.path.join(d, 'n.txt'))
            out = os.path.join(tmp, 'out')
            run = subprocess.run(PS + ['-File', os.path.join(HERE, 'parity_ab.ps1'), '-Base', roots[0], '-New', roots[1],
                                       '-Project', project, '-Scenes', 'A', '-Out', out, '-NoGpuLock'], capture_output=True, text=True)
            try:
                got = json.load(open(os.path.join(out, 'parity_ab.json'), encoding='utf-8-sig'))[-1]['Verdict']
            except OSError:
                got = run.stderr[-400:]
            check('parity_ab: ' + name, (run.returncode, got), (code, verdict))
            shutil.rmtree(out, ignore_errors=True)


def test_reference():
    stub_root = os.path.join(REPO, 'bin', 'windows-x86_64', 'StubLost')
    with tempfile.TemporaryDirectory() as tmp:
        try:
            compile_stub(STUB, os.path.join(stub_root, 'LuthShot', 'LuthShot.exe'))
            # A test project that exists is enough: the stub never opens it.
            project = os.path.join(tmp, 'Test.luthproj')
            open(project, 'w').close()
            for suite in SUITES:
                out = os.path.join(tmp, suite)
                run = subprocess.run(PS + ['-File', os.path.join(HERE, 'reference.ps1'), '-Suites', suite, '-Config', 'StubLost',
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
    test_parity()
    if '--quick' not in sys.argv:
        test_reference()
    print('%d failure(s)' % len(failures))
    sys.exit(1 if failures else 0)
