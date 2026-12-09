# SPDX-License-Identifier: BSD-2-Clause-Patent
"""Consumer and mutation checks over captures produced by the real C++ VM/SMMU paths."""
from pathlib import Path
import runpy
import struct
import subprocess
import sys

d = runpy.run_path('tools/erhai-gpu-vm-trace.py')
analyze, header, entry = d['analyze'], d['HEADER'], d['ENTRY']
out = Path(sys.argv[1])
raw = (out / 'generations.bin').read_bytes()
report = analyze(raw)
fault = next(f for f in report['faults'] if f['classification'] != 'inconclusive')
assert fault['classification'] == 'generation-reused-after-observation', report
assert fault['observed_handle'] != fault['current_handle'] and not fault['valid_for_observed_generation']
assert not report['loss_reasons'] and not report['lifetime_violations']
for name in ('loss', 'reset', 'read-race', 'polled'):
    result = analyze((out / (name + '.bin')).read_bytes())
    assert result['faults'] and all(f['classification'] == 'inconclusive' for f in result['faults'])
assert analyze((out / 'loss.bin').read_bytes())['loss_reasons'] == ['dropped-events']
polled = analyze((out / 'polled.bin').read_bytes())
assert any(e['op'] == 8 and e['status'] == 1 and e['completed'] == e['issued'] == 0 for e in polled['events'])
corrupt = analyze((out / 'corruptions.bin').read_bytes())
assert [e['status'] for e in corrupt['events'] if e['op'] == 9][:3] == [5, 6, 6]
assert any(f['classification'] == 'same-generation-current-leaf-error' for f in corrupt['faults'])
# Raw group corruption and overwritten history cannot make a positive finding.
for mode in ('partial', 'zero-group', 'wrap', 'running'):
    bad = bytearray(raw)
    if mode == 'partial':
        struct.pack_into('<I', bad, header.size + entry.size + 8, 0)
    elif mode == 'zero-group':
        bad[header.size:header.size + len(d['FIELDS']) * entry.size] = bytes(len(d['FIELDS']) * entry.size)
    elif mode == 'wrap':
        struct.pack_into('<Q', bad, 32, 32769)
    else:
        struct.pack_into('<I', bad, 16, 1)
    result = analyze(bad)
    assert result['loss_reasons'] and not result['lifetime_violations']
    assert all(f['classification'] == 'inconclusive' for f in result['faults'])
try:
    analyze(raw[:-1])
    raise AssertionError('truncated input accepted')
except ValueError:
    pass
# Mutate the production lifetime gate, not the test's expectation or an integer generation comparison.
a = Path('drivers/soc/gpu/PianoA830/adreno830')
k = a.parent / 'kits'
source = (a / 'NativeAdrenoVm.cpp').read_text()
assert source.count('if(busy)return kIOReturnBusy;') == 1
mutant = out / 'VmPremature.cpp'
mutant.write_text(source.replace('if(busy)return kIOReturnBusy;', 'if(false)return kIOReturnBusy;'))
flags = ['-std=c++23', '-O2', '-fsanitize=address,undefined', '-fno-sanitize-recover=all',
         '-DADRENO830_HOST_TEST', '-DADRENO830_MACOS']
for p in (out / 'host', a / 'tests', a, k / 'ArmSmmu4K', Path('drivers/soc/gpu/include'), a / 'platform/sm8750'):
    flags += ['-I' + str(p)]
obj = out / 'VmPremature.o'
subprocess.run(['c++', *flags, '-c', str(mutant), '-o', str(obj)], check=True)
objects = sorted(p for p in (out / 'obj').glob('*.o') if p.name != 'NativeAdrenoVm.o')
exe = out / 'premature'
subprocess.run(['c++', *flags, *(str(p) for p in objects), str(obj), '-lpthread', '-o', str(exe)], check=True)
failed = subprocess.run([str(exe), str(out)], capture_output=True, text=True)
assert failed.returncode and 'h.vm.unmap(n)==kIOReturnBusy' in failed.stderr, failed.stderr
# Allow the mutant to finish the deliberately unsafe sequence; the actual formatter and shipped decoder must reject reuse.
subprocess.run([str(exe), str(out), '--premature'], check=True)
unsafe = analyze((out / 'premature.bin').read_bytes())
assert unsafe['lifetime_violations'], unsafe
assert any(f['classification'] == 'generation-reused-after-observation' for f in unsafe['faults'])
assert all(not f['valid_for_observed_generation'] for f in unsafe['faults'])
lossy_unsafe = bytearray((out / 'premature.bin').read_bytes())
struct.pack_into('<Q', lossy_unsafe, 48, 1)
assert not analyze(lossy_unsafe)['lifetime_violations']
print('VM raw decoder: PASS; premature-unmap mutant rejected by busy test and identified by history consumer')
# Omit actual page-table publication: the production-VM contract test must now fail, not merely compare two encoders.
paged = k / 'ArmSmmu4K/ArmSmmu4KPaged.c'
paged_source = paged.read_text()
assert paged_source.count('table[i]=physical|x->leaf_bits;') == 1
missing = out / 'PagedMissing.c'
missing.write_text(paged_source.replace('table[i]=physical|x->leaf_bits;', 'table[i]=0;'))
missing_obj = out / 'PagedMissing.o'
subprocess.run(['cc', '-std=c11', '-O2', '-fsanitize=address,undefined', '-fno-sanitize-recover=all',
                '-I' + str(k / 'ArmSmmu4K'), '-c', str(missing), '-o', str(missing_obj)], check=True)
objects = sorted(p for p in (out / 'obj').glob('*.o') if p.name != 'ArmSmmu4KPaged.o')
exe = out / 'missing-pte'
subprocess.run(['c++', *flags, *(str(p) for p in objects), str(missing_obj), '-lpthread', '-o', str(exe)], check=True)
failed = subprocess.run([str(exe), str(out)], capture_output=True, text=True)
assert failed.returncode and 'FAIL line' in failed.stderr, failed.stderr
print('Missing-PTE publication mutant: rejected by production VM contract')
