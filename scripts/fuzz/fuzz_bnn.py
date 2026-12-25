#!/usr/bin/env python3
"""Fuzz BNN (threshold) constraints. The solver must be built with -DENABLE_TESTING=ON

Usage: ./fuzz_bnn.py --exec ../../build_bnn/cryptominisat5 [--fuzzlim N] [--seed N]
"""

import argparse
import os
import random
import subprocess
import sys
from types import SimpleNamespace

import fuzz


def rnd_lit(vs):
    return random.choice(vs) * random.choice([1, -1])


def generate(no_out=False):
    """Returns nvars, clauses, xors, bnns; a BNN is (lits, cutoff, out or None)"""
    n = random.choice([10, 20, 40, 80, 130, 200])
    vs = list(range(1, n + 1))
    ratio = random.choice([1.0, 2.0, 3.0, 3.8, 4.2])
    cls = [[v * random.choice([1, -1]) for v in random.sample(vs, 3)]
           for _ in range(int(n * ratio))]
    # equivalences, so that BNNs get their literals replaced
    for _ in range(random.choice([0, 0, 1, 3, n // 5])):
        a, b = random.sample(vs, 2)
        b *= random.choice([1, -1])
        cls += [[a, -b], [-a, b]]
    xors = []
    if random.random() < 0.3:
        xors = [[v * random.choice([1, -1]) for v in random.sample(vs, random.randint(3, 6))]
                for _ in range(random.randint(1, n // 4))]
    bnns = []
    for _ in range(random.choice([1, 2, 5, 10, n // 3])):
        size = random.randint(2, min(n, random.choice([5, 10, 30])))
        lits = [v * random.choice([1, -1]) for v in random.sample(vs, size)]
        cutoff = min(max(size // 2 + random.randint(-2, 2), 0), size + 1)
        out = rnd_lit(vs) if not no_out and random.random() < 0.5 else None
        bnns.append((lits, cutoff, out))
    return n, cls, xors, bnns


def write_bnn_cnf(fname, prob):
    n, cls, xors, bnns = prob
    with open(fname, "w") as f:
        f.write("p cnf %d %d\n" % (n, len(cls) + len(xors) + len(bnns)))
        for c in cls:
            f.write(" ".join(map(str, c)) + " 0\n")
        for x in xors:
            f.write("x" + " ".join(map(str, x)) + " 0\n")
        for lits, cutoff, out in bnns:
            f.write("b " + " ".join(map(str, lits)) + " 0 %d" % cutoff)
            f.write("\n" if out is None else " %d\n" % out)


def write_plain_cnf(fname, prob):
    n, cls, xors, bnns = prob
    cls = [list(c) for c in cls]
    nv = n
    for x in xors:
        for m in range(1 << len(x)):
            if bin(m).count("1") % 2 == 1:
                continue
            # m: which literals are true; forbid all even-parity assignments
            cls.append([-l if (m >> i) & 1 else l for i, l in enumerate(x)])
    for lits, cutoff, out in bnns:
        # prev[j] <-> at least j of the literals so far are true
        nv += 1
        true = nv
        cls.append([true])
        prev = [true] + [-true] * (len(lits) + 1)
        for l in lits:
            cur = [true]
            for j in range(1, len(lits) + 2):
                nv += 1
                s = nv
                cls += [[-prev[j], s], [-prev[j - 1], -l, s],
                        [prev[j], prev[j - 1], -s], [prev[j], l, -s]]
                cur.append(s)
            prev = cur
        res = prev[cutoff]
        cls += [[res]] if out is None else [[-out, res], [out, -res]]
    with open(fname, "w") as f:
        f.write("p cnf %d %d\n" % (nv, len(cls)))
        for c in cls:
            f.write(" ".join(map(str, c)) + " 0\n")


def model_error(prob, model):
    _, cls, xors, bnns = prob

    def t(l):
        return model.get(abs(l), False) == (l > 0)
    for c in cls:
        if not any(map(t, c)):
            return "clause %s" % c
    for x in xors:
        if sum(map(t, x)) % 2 != 1:
            return "xor %s" % x
    for lits, cutoff, out in bnns:
        if (sum(map(t, lits)) >= cutoff) != (True if out is None else t(out)):
            return "bnn %s cutoff %d out %s" % (lits, cutoff, out)
    return None


def run(cmd, tout):
    """Returns retcode, 'SAT'/'UNSAT'/None, model, output; retcode is None on timeout"""
    try:
        p = subprocess.run(cmd, stdout=subprocess.PIPE, stderr=subprocess.STDOUT,
                           timeout=tout, universal_newlines=True)
    except subprocess.TimeoutExpired:
        return None, None, {}, ""
    res, model = None, {}
    for line in p.stdout.splitlines():
        if line.startswith("s SATISFIABLE"):
            res = "SAT"
        elif line.startswith("s UNSATISFIABLE"):
            res = "UNSAT"
        elif line.startswith("v "):
            for l in map(int, line[2:].split()):
                if l != 0:
                    model[abs(l)] = l > 0
    return p.returncode, res, model, p.stdout


def main():
    parser = argparse.ArgumentParser(description=__doc__)
    parser.add_argument("--exec", dest="solver", default="../../build_bnn/cryptominisat5")
    parser.add_argument("--seed", type=int, default=None)
    parser.add_argument("--fuzzlim", type=int, default=None)
    parser.add_argument("--tout", type=int, default=20)
    parser.add_argument("--keepgoing", action="store_true")
    parser.add_argument("--noout", action="store_true", help="No BNN has an output literal")
    parser.add_argument("--defopts", action="store_true", help="Only the solver's default options")
    args = parser.parse_args()

    os.makedirs("out", exist_ok=True)
    fuzz.options = SimpleNamespace(solver=args.solver, verbose=False, gauss=False, novalgrind=True)
    tester = fuzz.Tester()
    tester.frat = False
    seed = args.seed if args.seed is not None else random.randint(0, 10**8)
    num = failed = 0
    while args.fuzzlim is None or num < args.fuzzlim:
        random.seed(seed)
        prob = generate(args.noout)
        tester.this_gauss_on = True
        opts = tester.random_options() if not args.defopts and random.random() < 0.8 else " --zero-exit-status "
        fname = "out/bnn-%d-%d.cnf" % (os.getpid(), seed)
        write_bnn_cnf(fname, prob)
        cmd = [args.solver] + fuzz.shlex.split(opts) + ["--threads", "1", fname]
        ret, res, model, out = run(cmd, args.tout)

        err = None
        if ret is not None and ret != 0:
            err = "return code %d: %s" % (ret, " | ".join(
                l for l in out.splitlines()
                if "Assertion `" in l or "ERROR" in l or "ASSERTION FAIL" in l)[:600])
        elif res == "SAT":
            err = model_error(prob, model)
            err = err and "wrong model: " + err
        elif res == "UNSAT":
            plain = fname + ".plain"
            write_plain_cnf(plain, prob)
            if run([args.solver, "--zero-exit-status", plain], args.tout)[1] == "SAT":
                err = "said UNSAT, but it is SAT"
            os.unlink(plain)

        num += 1
        if err:
            failed += 1
            print("FAIL seed %d: %s\n  %s" % (seed, err, fuzz.shlex.join(cmd)), flush=True)
            if not args.keepgoing:
                sys.exit(1)
        else:
            os.unlink(fname)
        if tester.sqlitedbfname and os.path.exists(tester.sqlitedbfname):
            os.unlink(tester.sqlitedbfname)
        seed += 1
    print("%d rounds, %d failed" % (num, failed))
    sys.exit(1 if failed else 0)


if __name__ == "__main__":
    main()
