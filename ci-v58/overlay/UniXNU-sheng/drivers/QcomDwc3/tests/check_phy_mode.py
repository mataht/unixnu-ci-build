#!/usr/bin/env python3
"""Run the driver's PHY mode, orientation and clock selection code against a small model of the combo PHY."""
from pathlib import Path
import subprocess
import tempfile

ROOT = Path(__file__).resolve().parents[1]
source = (ROOT / 'QcomDwc3.cpp').read_text()


def function(signature):
    start = source.index(signature)
    opening = source.index('{', start)
    depth, end = 1, opening + 1
    while depth:
        depth += (source[end] == '{') - (source[end] == '}')
        end += 1
    return source[start:end]


names = ['void selectUtmiClock() {', 'void selectPipeClock() {', 'bool superSpeedInit(bool hostMode = false) {', 'void setCoreRole(int role) {',
         'void followOrientation(bool hostMode) {', 'extern "C" int qcom_qmp_set_dp_mode(']
if 'void restoreUsb3Phy(' in source:
    names.insert(3, 'void restoreUsb3Phy(')
with tempfile.TemporaryDirectory() as tmp:
    out = Path(tmp)
    (out / 'phy-mode.inc').write_text('\n\n'.join(function(n) for n in names) + '\n')
    exe = out / 'phy-mode-host'
    subprocess.run(['c++', '-std=c++17', '-Wall', '-Wextra', '-Werror', '-Wno-unused-function', '-g', '-fsanitize=address,undefined',
                    '-I', str(ROOT), '-I', str(out), str(ROOT / 'tests/phy_mode_host.cpp'), '-o', str(exe)], check=True)
    raise SystemExit(subprocess.run([str(exe)]).returncode)
