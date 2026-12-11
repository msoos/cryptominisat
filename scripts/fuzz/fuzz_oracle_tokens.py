#!/usr/bin/env python3
# Fuzz Solver::oracle_vivif/oracle_sparsify via `cryptominisat5 --oraclerun TOKEN --oracleout`:
# the output must be equivalent to the input (ganak: |F| = |F'| = |F and F'|), and
# --oraclerotate 0/1 must give the same output when no budget ran out.
# Usage: fuzz_oracle_tokens.py [--num N] [--seed S] [--cms BIN] [--ganak BIN] [--fuzzer BIN]

import argparse
import os
import random
import re
import subprocess
import sys

TOKENS = ["oracle-sparsify", "oracle-sparsify-fast", "oracle-vivif", "oracle-vivif-skipbins",
          "oracle-vivif-fast", "oracle-vivif-veryfast", "oracle-vivif-sparsify",
          "oracle-vivif-sparsify-mustfinish"]
HERE = os.path.dirname(os.path.realpath(__file__))
SAT = os.path.realpath(os.path.join(HERE, "../../.."))


def read_cnf(fname):
    nvars, cls = 0, []
    with open(fname) as f:
        for line in f:
            if line.startswith("p "):
                nvars = int(line.split()[2])
            elif line.strip() and line[0] not in "cp":
                cls.append(line.strip())
    return nvars, cls


def write_cnf(fname, nvars, cls):
    with open(fname, "w") as f:
        f.write("p cnf %d %d\n" % (nvars, len(cls)))
        for c in cls:
            f.write(c + "\n")


def count(args, fname):
    out = subprocess.run([args.ganak, "--arjun", "0", "--maxcache", "200", fname],
                         stdout=subprocess.PIPE, stderr=subprocess.STDOUT, text=True, timeout=60).stdout
    m = re.search(r"^c s exact arb int (\d+)", out, re.M)
    if not m:
        raise RuntimeError("no count from ganak on %s:\n%s" % (fname, out[-2000:]))
    return int(m.group(1))


def oraclerun(args, opts, cnf, out):
    p = subprocess.run([args.cms, "--verb", "1", "--oracleout", out] + opts + [cnf],
                       stdout=subprocess.PIPE, stderr=subprocess.STDOUT, text=True, timeout=60)
    if p.returncode != 0 or "[oraclerun]" not in p.stdout:
        raise RuntimeError("cms failed (%d):\n%s" % (p.returncode, p.stdout[-3000:]))
    budget_out = "T-out: Y" in p.stdout or "aborting" in p.stdout or re.search(r"oracle uknown: [1-9]", p.stdout)
    return p.stdout, bool(budget_out)


def one(args, seed, d):
    rng = random.Random(seed)
    cnf = os.path.join(d, "in-%d.cnf" % seed)
    with open(cnf, "w") as f:
        subprocess.run([args.fuzzer, str(seed), "0", "10", str(rng.randint(12, 40)), "2"],
                       stdout=f, check=True)
    nvars, cls = read_cnf(cnf)
    if nvars < 12:
        return "skip"
    opts = ["--oraclerun", rng.choice(TOKENS),
            "--oraclemult", rng.choice(["1", "1", "0.01", "0.0001"]),
            "--oraclefindbins", str(rng.choice([0, 1, 6])),
            "--oraclegetlearnts", str(rng.randint(0, 1)),
            "--oracleremovedislearnt", str(rng.randint(0, 1)),
            "--oraclepretrig", str(rng.choice([0, 1, 200])),
            "--seed", str(rng.randint(0, 100))]
    outs = []
    for rot in [0, 1]:
        out = os.path.join(d, "out-%d-rot%d.cnf" % (seed, rot))
        try:
            stdout, budget_out = oraclerun(args, opts + ["--oraclerotate", str(rot)], cnf, out)
        except RuntimeError as e:
            return "FAIL seed %d opts %s --oraclerotate %d: %s" % (seed, " ".join(opts), rot, str(e)[-600:])
        outs.append((out, budget_out, re.findall(r"(?:removed|lits-rem): (\d+)", stdout),
                     any(int(u) for u in re.findall(r"learnt-units: (\d+)", stdout))))

    cnt_in = count(args, cnf)
    for out, _, _, _ in outs:
        onvars, ocls = read_cnf(out)
        both = os.path.join(d, "both-%d.cnf" % seed)
        write_cnf(both, max(nvars, onvars), cls + ocls)
        c_out, c_both = count(args, out), count(args, both)
        if onvars != nvars or not cnt_in == c_out == c_both:
            return "FAIL seed %d opts %s: nvars %d/%d count in %d out %d both %d (%s)" % (
                seed, " ".join(opts), nvars, onvars, cnt_in, c_out, c_both, out)
    # Same removal decisions; the outputs also match unless a learnt unit simplified
    # them. An UNSAT input may be found UNSAT by one run only.
    if cnt_in != 0 and not outs[0][1] and not outs[1][1]:
        if outs[0][2] != outs[1][2]:
            return "FAIL seed %d opts %s: --oraclerotate 0/1 removed %s vs %s" % (
                seed, " ".join(opts), outs[0][2], outs[1][2])
        if not outs[0][3] and not outs[1][3] and open(outs[0][0]).read() != open(outs[1][0]).read():
            return "FAIL seed %d opts %s: --oraclerotate 0/1 outputs differ" % (seed, " ".join(opts))
    return "ok"


def main():
    p = argparse.ArgumentParser()
    p.add_argument("--num", type=int, default=100)
    p.add_argument("--seed", type=int, default=random.randint(0, 10**8))
    p.add_argument("--cms", default=os.path.join(SAT, "cryptominisat/build/cryptominisat5"))
    p.add_argument("--ganak", default=os.path.join(SAT, "ganak/build/ganak"))
    p.add_argument("--fuzzer", default=os.path.join(SAT, "count_fuzzer/generators/biere-fuzz"))
    p.add_argument("--dir", default="fuzz-oracle-tokens-out")
    args = p.parse_args()
    os.makedirs(args.dir, exist_ok=True)
    stats = {}
    for i in range(args.num):
        seed = args.seed + i
        res = one(args, seed, args.dir)
        key = "FAIL" if res.startswith("FAIL") else res
        stats[key] = stats.get(key, 0) + 1
        if key == "FAIL":
            print(res, flush=True)
        else:
            for f in os.listdir(args.dir):
                if re.search(r"-%d(-rot[01])?\.cnf$" % seed, f):
                    os.unlink(os.path.join(args.dir, f))
    print("seed %d num %d: %s" % (args.seed, args.num, stats))
    sys.exit(1 if "FAIL" in stats else 0)


if __name__ == "__main__":
    main()
