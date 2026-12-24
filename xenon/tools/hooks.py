#!/usr/bin/env python3
"""The translated functions the port listens to: WPADControlMotor (0x801E1620) tells xenon_rumble.cpp what the game asked
for, before its own body. After abi_opt.py."""
import glob, os
ROOT = os.path.dirname(os.path.dirname(os.path.dirname(os.path.abspath(__file__))))
A = 'XN_FX(fx_801E1620)\n{\n    uint64_t xr; (void)xr;\n'
done = 0
for p in glob.glob(ROOT + '/generated_nsmbw/build_shards/nsmbw_all/shard_*.cpp'):
    s = open(p).read()
    if 'XnRumbleHook' in s: done += 1; continue
    if A not in s: continue
    open(p, 'w').write(s.replace(A, 'extern "C" void XnRumbleHook(uint32_t chan, uint32_t command);\n' + A + '    XnRumbleHook(r3, r4);\n', 1)); done += 1
assert done == 1, 'WPADControlMotor was not found'
