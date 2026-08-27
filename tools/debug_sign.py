#!/usr/bin/env python3
"""Debug: large-k invariant with fixed values."""
import importlib.util
import random

spec = importlib.util.spec_from_file_location("ms", "tools/module_sign.py")
ms = importlib.util.module_from_spec(spec)
spec.loader.exec_module(ms)

for trial in range(5):
    k = random.randrange(1, ms.N)
    d = random.randrange(1, ms.N)
    qx, qy = ms.point_mul(d, ms.GX, ms.GY)
    p1 = ms.point_mul(k, qx, qy)
    p2 = ms.point_mul((k * d) % ms.N, ms.GX, ms.GY)
    ok = p1 == p2
    print("trial %d: k*(dG)==(kd)G -> %s" % (trial, ok))
    if not ok:
        print("  p1 =", p1)
        print("  p2 =", p2)
        print("  k=%d d=%d (kd mod N)=%d" % (k, d, (k * d) % ms.N))
        break
