#!/usr/bin/env python3
# SPDX-License-Identifier: BSD-2-Clause-Patent
"""Verify ErhaiDpuBoard.h panel chromaticities, HiDPI limits, SMMU slot size and ProductID."""
from pathlib import Path
import re
import sys
import tomllib


def main():
    header = Path(sys.argv[1]).read_text()
    board = tomllib.loads(Path('boards/erhai/board.toml').read_text())
    panel = board['display']['panel']
    hidpi = board['display']['hidpi']
    pw, ph = panel['active']

    modes = []
    for pct in hidpi['scales_percent']:
        lw = (pw * 100 + pct // 2) // pct
        lh = (ph * 100 + pct // 2) // pct
        modes.append((2 * lw, 2 * lh))
    assert modes == [(4522, 3200), (3876, 2742), (3392, 2400), (3016, 2134), (2714, 1920)], modes

    max_w = (max(w for w, _ in modes) + 127) & ~127
    max_h = (max(h for _, h in modes) + 127) & ~127
    assert (max_w, max_h) == (4608, 3200)

    needed = max_w * max_h * 4 + 5 * 4096
    slot_bytes = 32 << 20
    while slot_bytes < needed:
        slot_bytes <<= 1
    assert slot_bytes == 64 << 20

    product_ascii = int.from_bytes(('A' + str(hidpi['product_id'])).encode('ascii'), 'little')
    assert product_ascii == 0x303436343341

    values = {m[1]: int(m[2].rstrip('uUlL'), 0)
              for m in re.finditer(r'constexpr\s+uint(?:32|64)_t\s+(\w+)\s*=\s*([^;]+);', header)}
    assert values['kRenderMaxWidth'] == max_w, values
    assert values['kRenderMaxHeight'] == max_h, values
    assert values['kSmmuSlotBytes'] == slot_bytes, values
    assert values['kProductId'] == hidpi['product_id'], values
    assert values['kBuiltinProductId'] == product_ascii, values
    # CSS Color 4, lin_P3_to_XYZ: the columns are unit R, G, B; their sum is D65.
    # Recover xy from those independent tristimulus values to within half a 16.16 step.
    primaries = [(608311 / 1250200, 35783 / 156275, 0),
                 (189793 / 714400, 247089 / 357200, 32229 / 714400),
                 (198249 / 1000160, 198249 / 2500400, 5220557 / 5000800)]
    white = tuple(map(sum, zip(*primaries)))
    for name, xyz in zip(('Red', 'Green', 'Blue', 'White'), [*primaries, white]):
        for axis, component in zip('XY', xyz[:2]):
            key = f'kPanel{name}{axis}'
            assert abs(values[key] - component / sum(xyz) * 65536) <= 0.5, (key, values[key])
    print('panel chromaticities match Display P3 including D65: passed')
    print('board-derived HiDPI limits, 64 MiB SMMU window and SkyLight ProductID: passed')


if __name__ == '__main__':
    main()
