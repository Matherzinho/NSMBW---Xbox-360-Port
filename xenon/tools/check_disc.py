#!/usr/bin/env python3
"""check_disc.py <folder>: is this the program of the European disc, revision 1?"""
import hashlib, os, sys
SHA1 = {
    "d_basesNP.rel": "26489b617718794722b621b7ea4f37bd511a06c3",
    "d_en_bossNP.rel": "99e2eb3a9c7ce63f3ea10345e80ae17dc87bca29",
    "d_enemiesNP.rel": "7c3a0d8f6504d961f283c32301e360fae5a85007",
    "d_profileNP.rel": "36c707dab0373f5e5501ef3cae9195cb5298856b",
    "wiimj2d.dol": "0b4cebde1fc6d47d3148fa357d384c46feb0b9e8",
}
bad = [n for n, h in SHA1.items() if hashlib.sha1(open(os.path.join(sys.argv[1], n), "rb").read()).hexdigest() != h]
if bad: sys.exit("Not the European disc (PAL), revision 1: " + ", ".join(bad))
print("Disc: PAL, revision 1")
