#!/usr/bin/env python3
# SPDX-License-Identifier: BSD-2-Clause-Patent
"""Decode a stopped erhai-bench .gpu.bin in reservation order (never timestamp order).

Evidence is CPU observation/current-state only, not historical SMMU TLB contents.
Any loss, partial group, wrap, reset or overlapping transaction fails closed.
"""
import argparse
import json
from pathlib import Path
import struct

HEADER = struct.Struct('<8I3Q')
ENTRY = struct.Struct('<Q4I')
FIELDS = ('op vm memory bo handle cpu iova bytes jobs last_use completed issued status '
          'expected descriptor related related_epoch').split()
NAMES = ('', 'map-begin', 'map-commit', 'unmap-decision', 'tlb-done', 'import', 'bo-map',
         'bo-free', 'fault-observed', 'current-state', 'fault-read-begin')


def decode(raw):
    if len(raw) < HEADER.size:
        raise ValueError('truncated trace header')
    magic, version, size, cap, on, numer, denom, epoch, end, now, dropped = HEADER.unpack_from(raw)
    if (magic != 0x31525445 or version != 2 or size != ENTRY.size or not denom or not numer
            or cap < len(FIELDS) or cap & (cap - 1) or len(raw) != HEADER.size + cap * size):
        raise ValueError('invalid trace layout (requires current version 2)')
    reasons = (['capture-running'] if on else []) + (['dropped-events'] if dropped else [])
    if end > cap:
        reasons.append('wrapped-history')
    events = []
    pos = max(0, end - cap)
    while pos < end:
        row = ENTRY.unpack_from(raw, HEADER.size + (pos % cap) * size)
        if row[1] & 255 != 10:
            if row[1] not in (*range(1, 10), *range(16, 26)):
                reasons.append('invalid-reserved-slot')
            pos += 1
            continue
        group = [ENTRY.unpack_from(raw, HEADER.size + ((pos + n) % cap) * size)
                 for n in range(min(len(FIELDS), end - pos))]
        if (len(group) != len(FIELDS) or any(r[1] != 10 | n << 8 or r[2] != pos & 0xffffffff
                                           or r[0] != row[0] for n, r in enumerate(group))):
            reasons.append('partial-group')
            pos += 1
            continue
        e = dict(zip(FIELDS, (r[3] | r[4] << 32 for r in group)))
        e.update(sequence=pos + 1, epoch=epoch, time=row[0])
        if not 0 < e['op'] < len(NAMES):
            reasons.append('unknown-event')
        else:
            e['event'] = NAMES[e['op']]
            events.append(e)
        pos += len(FIELDS)
    return events, sorted(set(reasons))


def contains(e, address):
    return e['iova'] <= address < e['iova'] + e['bytes']


def analyze(raw):
    events, reasons = decode(raw)
    live, pending, faults, results, violations, begins, decisions = {}, {}, {}, [], [], {}, {}
    for e in events:
        key = (e['vm'], e['handle'])
        if e['op'] == 1:
            pending[key] = e
        elif e['op'] == 2:
            if key not in pending:
                reasons.append('missing-map-begin')
            live[key] = e
            pending.pop(key, None)
        elif e['op'] == 3:
            decisions[key] = e
            if e['status'] == 0:
                pending[key] = e
        elif e['op'] == 4:
            decision = decisions.pop(key, None)
            if decision is None:
                reasons.append('missing-unmap-decision')
            distance = (e['last_use'] - e['completed']) & 0xffffffff
            if (decision and decision['status']) or e['jobs'] or (e['last_use'] and 0 < distance < 0x80000000):
                violations.append(e['sequence'])
            live.pop(key, None)
            pending.pop(key, None)
        elif e['op'] == 10:
            begins[e['sequence']] = (list(live.values()), list(pending.values()))
        elif e['op'] == 8:
            before, transactions = begins.get(e['related'], ([], [])) if e['related_epoch'] == e['epoch'] else ([], [])
            candidates = [m for m in before if contains(m, e['iova'])]
            transactions += [m for m in events if e['related'] < m['sequence'] < e['sequence'] and m['op'] in (1, 2, 3, 4)]
            uncertain = any(contains(m, e['iova']) for m in transactions)
            faults[e['sequence']] = (e, candidates[0] if len(candidates) == 1 and not uncertain else None)
        elif e['op'] == 9:
            if e['related_epoch'] and e['related_epoch'] != e['epoch']:
                reasons.append('cross-capture-fault')
            f, old = faults.get(e['related'], (None, None)) if e['related_epoch'] == e['epoch'] else (None, None)
            if f and f['iova'] != e['iova']:
                old = None
            valid = bool(old and old['handle'] == e['handle'] and old['vm'] == e['vm'] and e['status'] == 4)
            classification = 'inconclusive'
            if not reasons and f and old:
                if old['vm'] == e['vm'] and old['handle'] != e['handle'] and key in live and live[key]['sequence'] > f['sequence']:
                    classification = 'generation-reused-after-observation'
                elif old['handle'] == e['handle'] and e['status'] in (5, 6):
                    classification = 'same-generation-current-leaf-error'
            results.append(dict(fault_sequence=e['related'], fault_epoch=e['related_epoch'],
                                current_sequence=e['sequence'], observed_handle=old['handle'] if old else None,
                                current_handle=e['handle'], valid_for_observed_generation=valid and not reasons,
                                classification=classification, evidence='cpu-observation/current-state'))
    related = {(r['fault_epoch'], r['fault_sequence']) for r in results}
    for seq, (f, old) in faults.items():
        if (f['epoch'], seq) not in related:
            results.append(dict(fault_epoch=f['epoch'], fault_sequence=seq, classification='inconclusive',
                                valid_for_observed_generation=False, evidence='missing-current-state'))
    # A later malformed group also taints earlier apparent conclusions.
    if reasons:
        violations = []
        for r in results:
            r.update(classification='inconclusive', valid_for_observed_generation=False)
    return dict(events=events, faults=results, loss_reasons=sorted(set(reasons)), lifetime_violations=violations)


def main():
    parser = argparse.ArgumentParser(description=__doc__)
    parser.add_argument('capture', type=Path)
    args = parser.parse_args()
    try:
        print(json.dumps(analyze(args.capture.read_bytes()), indent=2))
    except (OSError, ValueError) as error:
        parser.exit(1, f'{error}\n')


if __name__ == '__main__':
    main()
