#!/usr/bin/env python3
# SPDX-License-Identifier: MIT
"""Check the move-elimination stop rule (docs/moves-20261213.md section 6).

usage: check-moves.py [-i] before.txt after.txt [-t PRINT]
before/after are tools/pco-stats/run.sh result files (one line per shader/stage:
`name stage stat=value ...`). Exit status 1 means the stop rule fired and the
change must be reverted; 0 means every check passed.

-i  only check that the two files are byte-identical (the kill-bit check: the base
    tree against this tree built with PCO_DEBUG=no_regcoal,no_uub). The delta
    checks below are skipped, because an identical file has no delta by design.
-t  additionally print the full per-shader table (default: only what changed).

Stops:
  1. total igrps not down, or more shaders hurt than helped;
  2. temps up by more than 2 on any shader;
  3. a shader with spills after the change that had none before;
  4. code_size up on a shader whose igrps did not go down;
  5. (-i) the files are not identical.

Written 2026-12-13 under the build ban: never run. Nothing here is a measurement.
"""
import argparse
import sys

LIMIT_TEMPS = 2


def load(path):
    out = {}
    with open(path) as f:
        for line in f:
            fields = line.split()
            if len(fields) < 3:
                continue
            stats = {}
            for kv in fields[2:]:
                if "=" not in kv:
                    continue
                k, v = kv.split("=", 1)
                try:
                    stats[k] = int(v)
                except ValueError:
                    pass
            out[(fields[0], fields[1])] = stats
    return out


def main():
    ap = argparse.ArgumentParser()
    ap.add_argument("before")
    ap.add_argument("after")
    ap.add_argument("-i", action="store_true",
                    help="only check that the two files are byte-identical")
    ap.add_argument("-t", action="store_true", help="print every shader")
    a = ap.parse_args()

    stops = []

    if a.i:
        with open(a.before, "rb") as f:
            b_raw = f.read()
        with open(a.after, "rb") as f:
            n_raw = f.read()
        if b_raw == n_raw:
            print("identical: the bits restore the base tree exactly")
            return 0

        print("\nSTOP — revert the commit:")
        print("  - kill-bit check: the files differ (a PCO_DEBUG bit leaks)")
        return 1

    b, n = load(a.before), load(a.after)
    keys = sorted(set(b) & set(n))

    missing = sorted(set(b) - set(n))
    if missing:
        sys.stderr.write("only in before: " +
                         ", ".join("/".join(k) for k in missing) + "\n")

    total_b = sum(b[k].get("igrps", 0) for k in keys)
    total_n = sum(n[k].get("igrps", 0) for k in keys)
    helped = sum(1 for k in keys if n[k].get("igrps", 0) < b[k].get("igrps", 0))
    hurt = sum(1 for k in keys if n[k].get("igrps", 0) > b[k].get("igrps", 0))

    print(f"igrps total: {total_b} -> {total_n} "
          f"({total_n - total_b:+d}, {100.0 * (total_n - total_b) / max(total_b, 1):+.1f}%)")
    print(f"igrps: {helped} shaders helped, {hurt} hurt, {len(keys)} shared")

    if total_n >= total_b:
        stops.append(f"igrps not down on the corpus total ({total_b} -> {total_n})")
    if hurt > helped:
        stops.append(f"more shaders hurt than helped ({helped} helped, {hurt} hurt)")

    rows = []
    for k in keys:
        bs, ns = b[k], n[k]
        d_igrps = ns.get("igrps", 0) - bs.get("igrps", 0)
        d_temps = ns.get("temps", 0) - bs.get("temps", 0)
        d_spills = ns.get("spills", 0) - bs.get("spills", 0)
        d_code = ns.get("code_size", 0) - bs.get("code_size", 0)

        if d_temps > LIMIT_TEMPS:
            stops.append(f"{'/'.join(k)}: temps {bs.get('temps')} -> {ns.get('temps')} "
                         f"(+{d_temps} over the +{LIMIT_TEMPS} limit)")
        if ns.get("spills", 0) > 0 and bs.get("spills", 0) == 0:
            stops.append(f"{'/'.join(k)}: spills 0 -> {ns.get('spills')}")
        elif d_spills > 0:
            stops.append(f"{'/'.join(k)}: spills {bs.get('spills')} -> {ns.get('spills')}")
        if d_code > 0 and d_igrps >= 0:
            stops.append(f"{'/'.join(k)}: code_size {bs.get('code_size')} -> "
                         f"{ns.get('code_size')} (+{d_code}) with igrps {d_igrps:+d}")

        if a.t or d_igrps or d_temps or d_spills or d_code:
            rows.append((k, d_igrps, d_temps, d_spills, d_code))

    if rows:
        print(f"\n{'shader':32} {'igrps':>7} {'temps':>7} {'spills':>7} {'bytes':>7}")
        for (name, stage), d_igrps, d_temps, d_spills, d_code in rows:
            print(f"{name + ' ' + stage:32} {d_igrps:+7d} {d_temps:+7d} "
                  f"{d_spills:+7d} {d_code:+7d}")

    if stops:
        print("\nSTOP — revert the commit:")
        for s in stops:
            print("  - " + s)
        return 1

    print("\nall checks passed (not a correctness gate: dEQP and the phone decide that)")
    return 0


if __name__ == "__main__":
    sys.exit(main())
