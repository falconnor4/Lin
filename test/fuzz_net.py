#!/usr/bin/env python3
"""Random programs: the net against an evaluator that is not the net.

fuzz_compile.py holds the function compiler to the net's answers, so a program the NET gets wrong -- or never
finishes -- passes it.  Both net faults found by hand were that kind: lists built by an accumulator read back in
n^2 interactions, and a fold that guessed which copy of a shared closure it stood for and ran a finished
recursion for ever (src/io.c, WHEN COPY 1 IS NOT A GUESS).  This holds the net to a reference: a call-by-need
evaluator of the same terms, written here from the language's meaning (64-bit wrapping arithmetic, `div`/`mod`
truncating with 0 for a zero divisor, `if` choosing lazily).

The programs are typed (numbers, functions of numbers, functions of functions) and made of what sharing makes
hard: closures used more than once, `if` choosing between lambdas, `let`-shared values, partial application,
recursion that builds closures in an accumulator, recursion through a function argument, and the tree and
counting recursions around them.  Every recursion counts a small number down, so each program finishes, in a
known number of reference steps.

Each program is run on the net alone (LIN_FN_OFF=1) and with the compiler, and both must print the reference's
answers.  A program that does not finish within the time bound is a failure too: the reference says how little
work it needed.  A failing program is shrunk -- subterms replaced by simpler ones of the same type while it still
fails the same way -- and written out whole, with its seed.

usage: fuzz_net.py <lin-binary> [count] [seed]          (default 60 programs, seed 1)
"""
import os
import random
import subprocess
import sys
import tempfile
import time

TIMEOUT = 20
slowest = [0.0]   # the longest run that finished: how far the time bound is from a real program's time
M64 = (1 << 64) - 1
OPS = ["add", "sub", "mul", "band", "bor", "bxor", "div", "mod"]
CMPS = ["lt", "gt", "eq", "leq", "geq"]
I, F, G, H = "I", "F", "G", "H"     # number, number -> number, number -> number -> number, F -> number


def wrap(x):
    x &= M64
    return x - (1 << 64) if x >> 63 else x


def arith(op, a, b):
    if op == "add": return wrap(a + b)
    if op == "sub": return wrap(a - b)
    if op == "mul": return wrap(a * b)
    if op == "band": return wrap(a & b)
    if op == "bor": return wrap(a | b)
    if op == "bxor": return wrap(a ^ b)
    if b == 0: return 0
    q = abs(a) // abs(b) * (1 if (a < 0) == (b < 0) else -1)     # (C's truncation)
    return wrap(q) if op == "div" else wrap(a - q * b)


def compare(op, a, b):
    return {"lt": a < b, "gt": a > b, "eq": a == b, "leq": a <= b, "geq": a >= b}[op]


class N:
    """A term: kind, type, payload (a literal, name, operator or binder) and subterms."""
    __slots__ = ("k", "t", "v", "s")

    def __init__(self, k, t, v=None, s=()):
        self.k, self.t, self.v, self.s = k, t, v, list(s)

    def lin(self):
        k, v, s = self.k, self.v, self.s
        if k == "lit": return str(v)
        if k == "var": return v
        if k in ("op", "cmp"): return f"({v} {s[0].lin()} {s[1].lin()})"
        if k == "if": return f"(if {s[0].lin()} {s[1].lin()} {s[2].lin()})"
        if k == "lam": return f"(\\{v} {s[0].lin()})"
        if k == "app": return "(" + " ".join(x.lin() for x in s) + ")"
        if k == "let": return f"(let (({v} {s[0].lin()})) {s[1].lin()})"
        raise ValueError(k)

    def copy(self):
        return N(self.k, self.t, self.v, [x.copy() for x in self.s])


class Out(Exception):
    pass


class Eval:
    """Call by need: an argument is a thunk forced at most once, as the net shares it."""

    def __init__(self, defs, budget):
        self.defs, self.budget, self.steps = defs, budget, 0
        self.glob = {}
        for name, body in defs:
            self.glob[name] = self.thunk(body, {})

    def thunk(self, e, env):
        cell = []

        def force():
            if not cell:
                cell.append(self.ev(e, env))
            return cell[0]
        return force

    def ev(self, e, env):
        self.steps += 1
        if self.steps > self.budget:
            raise Out()
        k, s = e.k, e.s
        if k == "lit": return e.v
        if k == "var": return (env[e.v] if e.v in env else self.glob[e.v])()
        if k == "op": return arith(e.v, self.ev(s[0], env), self.ev(s[1], env))
        if k == "cmp": return compare(e.v, self.ev(s[0], env), self.ev(s[1], env))
        if k == "if": return self.ev(s[1] if self.ev(s[0], env) else s[2], env)
        if k == "lam": return ("clo", e.v, s[0], env)
        if k == "let":
            env2 = dict(env); env2[e.v] = self.thunk(s[0], env)
            return self.ev(s[1], env2)
        if k == "app":
            f = self.ev(s[0], env)
            for a in s[1:]:
                _, x, body, cenv = f
                env2 = dict(cenv); env2[x] = self.thunk(a, env)
                f = self.ev(body, env2)
            return f
        raise ValueError(k)


class Gen:
    def __init__(self, r):
        self.r, self.n, self.defs = r, 0, []      # defs: (name, body, kind)

    def fresh(self, b="v"):
        self.n += 1
        return f"{b}{self.n}"

    def lit(self):
        return N("lit", I, self.r.randint(-4, 12))

    def count(self, env, d):
        """a counter argument: 0..7 whatever the expression's value"""
        if self.r.random() < 0.5:
            return N("lit", I, self.r.randint(0, 7))
        return N("op", I, "band", [self.num(env, min(d, 1)), N("lit", I, 7)])

    def cond(self, env, d):
        return N("cmp", None, self.r.choice(CMPS), [self.num(env, d - 1), self.num(env, d - 1)])

    def pick(self, env, t):
        vs = [x for x, ty in env if ty == t]
        return N("var", t, self.r.choice(vs)) if vs else None

    def num(self, env, d, calls=True):
        r = self.r
        if d <= 0 or r.random() < 0.2:
            v = self.pick(env, I) if r.random() < 0.75 else None
            return v or self.lit()
        c = r.random()
        if c < 0.22:
            return N("op", I, r.choice(OPS), [self.num(env, d - 1, calls), self.num(env, d - 1, calls)])
        if c < 0.34:
            return N("if", I, None, [self.cond(env, d), self.num(env, d - 1, calls), self.num(env, d - 1, calls)])
        if c < 0.50:
            return N("app", I, None, [self.fun(env, d - 1, calls), self.num(env, d - 1, calls)])
        if c < 0.58:
            return N("app", I, None, [self.fun2(env, d - 1, calls), self.num(env, d - 1, calls), self.num(env, d - 1, calls)])
        if c < 0.70:
            arg = self.calling(env, d - 1) if calls and self.defs and r.random() < 0.6 else self.fun(env, d - 1, calls)
            return N("app", I, None, [self.hof(env, d - 1, calls), arg])
        if c < 0.82:
            t = r.choice([I, I, F, G])
            x = self.fresh()
            bound = {I: self.num, F: self.fun, G: self.fun2}[t](env, d - 1, calls)
            return N("let", I, x, [bound, self.num(env + [(x, t)], d - 1, calls)])
        if calls and self.defs:
            return self.call(env, d)
        return self.num(env, d - 1, calls)

    def call(self, env, d):
        name, _, kind = self.r.choice(self.defs)
        f = N("var", None, name)
        if kind in ("count", "pick"):
            return N("app", I, None, [f, self.count(env, d), self.num(env, d - 1)])
        if kind == "tree":
            return N("app", I, None, [f, self.count(env, d)])
        if kind == "through":
            return N("app", I, None, [f, self.fun(env, d - 1), self.count(env, d)])
        if kind == "closures":
            return N("app", I, None, [f, self.count(env, d), self.fun(env, d - 1), self.num(env, d - 1)])
        raise ValueError(kind)

    def calling(self, env, d):
        """a closure over a recursion, counting from its own argument: \\x (r x ...) -- shared by every use of it
        a higher-order function makes, which is what the net copies lazily"""
        x = self.fresh("x")
        e2 = env + [(x, I)]
        name, _, kind = self.r.choice(self.defs)
        cnt = N("var", I, x) if kind != "tree" and self.r.random() < 0.5 else N("op", I, "band", [N("var", I, x), N("lit", I, 7)])
        f = N("var", None, name)
        if kind in ("count", "pick"): body = N("app", I, None, [f, cnt, self.num(e2, d)])
        elif kind == "tree": body = N("app", I, None, [f, cnt])
        elif kind == "through": body = N("app", I, None, [f, self.fun(e2, d), cnt])
        else: body = N("app", I, None, [f, cnt, self.fun(e2, d), self.num(e2, d)])
        return N("lam", F, x, [body])

    def fun(self, env, d, calls=True):
        r = self.r
        c = r.random()
        if d <= 0 or c < 0.15:
            v = self.pick(env, F)
            if v: return v
        if c < 0.55 or d <= 0:
            x = self.fresh("x")
            return N("lam", F, x, [self.num(env + [(x, I)], max(d - 1, 0), calls)])
        if c < 0.75:
            return N("if", F, None, [self.cond(env, d), self.fun(env, d - 1, calls), self.fun(env, d - 1, calls)])
        if c < 0.88:
            return N("app", F, None, [self.fun2(env, d - 1, calls), self.num(env, d - 1, calls)])
        x = self.fresh()
        return N("let", F, x, [self.num(env, d - 1, calls), self.fun(env + [(x, I)], d - 1, calls)])

    def fun2(self, env, d, calls=True):
        v = self.pick(env, G)
        if v and self.r.random() < 0.3:
            return v
        x, y = self.fresh("x"), self.fresh("y")
        body = self.num(env + [(x, I), (y, I)], max(d - 1, 0), calls)
        if self.r.random() < 0.25:
            return N("if", G, None, [self.cond(env, d), N("lam", G, x, [N("lam", F, y, [body])]),
                                     N("lam", G, x, [N("lam", F, y, [self.num(env + [(x, I), (y, I)], max(d - 1, 0), calls)])])])
        return N("lam", G, x, [N("lam", F, y, [body])])

    def hof(self, env, d, calls=True):
        f = self.fresh("f")
        e2 = env + [(f, F)]
        def uses(k):
            """arithmetic over uses of f, nested: the hang WHEN COPY 1 IS NOT A GUESS fixed needed a use inside an
            operand of the op another use is an operand of -- (add (f 1) (add (f 2) 0)) -- and flat
            (add (f 1) (f 2)) never showed it"""
            c = self.r.random()
            if k == 0 or c < 0.3:
                arg = N("lit", I, self.r.randint(0, 7)) if self.r.random() < 0.6 else self.num(e2, max(d - 1, 0), calls)
                return N("app", I, None, [N("var", F, f), arg])
            if c < 0.4:
                return self.lit()
            return N("op", I, self.r.choice(OPS[:6]), [uses(k - 1), uses(k - 1)])
        return N("lam", H, f, [uses(3)])

    # ---- recursive definitions, each counting a number down to 0
    def stop(self):
        """`eq` as often as `leq`: the counter never goes below 0 in the reference, but a copy the net runs by
        mistake can -- with `eq` it never stops (the fault WHEN COPY 1 IS NOT A GUESS fixed), with `leq` it does"""
        return N("cmp", None, self.r.choice(["eq", "leq"]), [N("var", I, "n"), N("lit", I, 0)])

    def define(self):
        r = self.r
        name = self.fresh("r")
        kind = r.choice(["count", "pick", "pick", "tree", "through", "closures"])
        d = 2
        if kind == "count":    # (r n a): an accumulator
            env = [("n", I), ("a", I)]
            body = N("lam", None, "n", [N("lam", None, "a", [N("if", I, None, [
                self.stop(), self.num(env, d),
                N("app", I, None, [N("var", None, name), N("op", I, "sub", [N("var", I, "n"), N("lit", I, 1)]), self.num(env, d)])])])])
        elif kind == "pick":   # (r n a): the next step is a lambda `if` chooses (tri)
            b = r.choice(["a", "b"])
            env = [("n", I), ("a", I)]
            inner = [("n", I), (b, I)] if b != "a" else env
            body = N("lam", None, "n", [N("lam", None, "a", [N("app", I, None, [N("if", F, None, [
                self.stop(),
                N("lam", F, b, [N("var", I, b) if r.random() < 0.5 else self.num(inner, d)]),
                N("lam", F, b, [N("app", I, None, [N("var", None, name), N("op", I, "sub", [N("var", I, "n"), N("lit", I, 1)]),
                                                   N("op", I, r.choice(OPS[:6]), [N("var", I, b), self.num(inner, d - 1)])])])]),
                N("var", I, "a")])])])
        elif kind == "tree":   # (r n): two calls a level
            env = [("n", I)]
            op = r.choice(["add", "sub", "bxor", "mul"])
            rec = lambda k: N("app", I, None, [N("var", None, name), N("op", I, "sub", [N("var", I, "n"), N("lit", I, k)])])
            body = N("lam", None, "n", [N("if", I, None, [N("cmp", None, "lt", [N("var", I, "n"), N("lit", I, 2)]),
                                                          self.num(env, d), N("op", I, op, [rec(1), rec(2)])])])
        elif kind == "through":   # (r f n): recursion through a function argument
            env = [("f", F), ("n", I)]
            body = N("lam", None, "f", [N("lam", None, "n", [N("if", I, None, [
                self.stop(),
                N("app", I, None, [N("var", F, "f"), self.num(env, d)]),
                N("op", I, r.choice(OPS[:6]), [N("app", I, None, [N("var", F, "f"), N("var", I, "n")]),
                                               N("app", I, None, [N("var", None, name), N("var", F, "f"), N("op", I, "sub", [N("var", I, "n"), N("lit", I, 1)])])])])])])
        else:                  # (r n g x): closures built up in an accumulator, applied at the end
            env = [("n", I), ("g", F)]
            x = self.fresh("x")
            step = N("lam", F, x, [N("app", I, None, [N("var", F, "g"), self.num(env + [(x, I)], d)])])
            body = N("lam", None, "n", [N("lam", None, "g", [N("if", F, None, [
                self.stop(), N("var", F, "g"),
                N("app", F, None, [N("var", None, name), N("op", I, "sub", [N("var", I, "n"), N("lit", I, 1)]), step])])])])
        self.defs.append((name, body, kind))


def program(r):
    g = Gen(r)
    for _ in range(r.randint(1, 3)):
        g.define()
    mains = [g.num([], 4) for _ in range(r.randint(1, 3))]
    if r.random() < 0.5:   # a probe: one closure over a recursion, used many times by a higher-order function
        mains.append(N("app", I, None, [g.hof([], 2), g.calling([], 1)]))
    return [(n, b) for n, b, _ in g.defs], mains


def source(defs, mains):
    return "".join(f"(define {n} {b.lin()})\n" for n, b in defs) + "".join(m.lin() + "\n" for m in mains)


BUDGET = 30000   # reference steps: a program this cheap takes the net well under a second, so the time bound is
                 # a hang and not slowness (measured: a tree recursion of 64k steps took the net 3.7 s, 9 s before
                 # src/io.c's fix -- slow, and counted as a hang when the budget was 200k)


def reference(defs, mains, budget=BUDGET):
    """the answers, one line a main, and the steps they took; None past the budget"""
    out, steps = [], 0
    for m in mains:
        e = Eval(defs, budget)
        try:
            out.append(f"=> {e.ev(m, {})}")
        except (Out, RecursionError, KeyError, TypeError, ValueError):   # (a shrink can unbind a variable or mistype)
            return None, None
        steps += e.steps
    return "\n".join(out), steps


def run(lin, src, mode, timeout):
    with tempfile.NamedTemporaryFile("w", suffix=".lin", delete=False) as f:
        f.write(src)
        path = f.name
    env = dict(os.environ)
    if mode == "net":
        env["LIN_FN_OFF"] = "1"
    try:
        t0 = time.time()
        p = subprocess.run([lin, path], capture_output=True, text=True, timeout=timeout, env=env)
        slowest[0] = max(slowest[0], time.time() - t0)
        return p.stdout.strip() + (("\n" + p.stderr.strip()) if p.returncode and p.stderr.strip() else "")
    except subprocess.TimeoutExpired:
        return None
    finally:
        os.unlink(path)


def verdict(lin, defs, mains, mode, timeout):
    """None when the mode prints the reference's answers, else what went wrong"""
    want, _ = reference(defs, mains)
    if want is None:
        return None
    got = run(lin, source(defs, mains), mode, timeout)
    if got is None:      # confirmed with twice the time: a loaded machine can stretch a 1 s run past the bound
        got = run(lin, source(defs, mains), mode, 2 * timeout)   # (measured: three fuzzers at once, a shrink step)
    if got is None:
        return "timeout"
    if got != want:
        return "wrong"
    return None


def subterms(e, path=()):
    yield path, e
    for i, s in enumerate(e.s):
        yield from subterms(s, path + (i,))


def replace(e, path, new):
    if not path:
        return new
    e = e.copy()
    e.s[path[0]] = replace(e.s[path[0]], path[1:], new)
    return e


def shrink(lin, defs, mains, mode, kind, timeout):
    """simpler terms of the same type while the program still fails the same way"""
    def fails(d, m):
        return verdict(lin, d, m, mode, timeout) == kind
    changed = True
    while changed:
        changed = False
        if len(mains) > 1:
            for i in range(len(mains)):
                m2 = mains[:i] + mains[i + 1:]
                if fails(defs, m2):
                    mains, changed = m2, True
                    break
            if changed:
                continue
        trees = [("main", i, m) for i, m in enumerate(mains)] + [("def", i, b) for i, (_, b) in enumerate(defs)]
        for where, i, root in trees:
            for path, sub in subterms(root):
                cands = []
                if sub.t == I and sub.k != "lit":
                    cands.append(N("lit", I, 0))
                cands += [s for s in sub.s if s.t is not None and s.t == sub.t]
                for c in cands:
                    new = replace(root, path, c)
                    d2, m2 = list(defs), list(mains)
                    if where == "main": m2[i] = new
                    else: d2[i] = (d2[i][0], new)
                    if fails(d2, m2):
                        defs, mains, changed = d2, m2, True
                        break
                if changed: break
            if changed: break
        if not changed:   # an unused definition
            for i, (n, _) in enumerate(defs):
                rest = source([], mains) + "".join(b.lin() for j, (_, b) in enumerate(defs) if j != i)
                if f"({n} " not in rest and fails(defs[:i] + defs[i + 1:], mains):
                    defs, changed = defs[:i] + defs[i + 1:], True
                    break
    return defs, mains


def main():
    if len(sys.argv) < 2:
        print(__doc__.strip().splitlines()[-1]); sys.exit(2)
    lin = sys.argv[1]
    # the engine and plugins must be built from this tree: the one check every shell entry point makes (test/common.sh)
    here = os.path.dirname(os.path.abspath(__file__))
    if subprocess.run(["bash", "-c", '. "$0/common.sh" && lin_test_env "$1"', here, os.path.abspath(lin)]).returncode:
        sys.exit(2)
    count = int(sys.argv[2]) if len(sys.argv) > 2 else 60
    seed = int(sys.argv[3]) if len(sys.argv) > 3 else 1
    sys.setrecursionlimit(20000)
    ran = skipped = 0
    fails = []
    for k in range(count):
        r = random.Random(seed * 100003 + k)
        defs, mains = program(r)
        want, steps = reference(defs, mains)
        if want is None:
            skipped += 1
            continue
        ran += 1
        for mode in ("net", "fn"):
            v = verdict(lin, defs, mains, mode, TIMEOUT)
            if v:
                got = run(lin, source(defs, mains), mode, TIMEOUT)
                sd, sm = shrink(lin, defs, mains, mode, v, TIMEOUT)
                sw, ss = reference(sd, sm)
                fails.append((k, mode, v, steps, source(defs, mains), want, got, source(sd, sm), sw, ss))
                print(f"fuzz_net: FAIL program {k} (seed {seed}) {mode}: {v}, the reference took {steps} steps", flush=True)
                break
    for k, mode, v, steps, src, want, got, ssrc, sw, ss in fails:
        print(f"\n---- program {k}, {mode}: {v} ({steps} reference steps)\n{src}want:\n{want}\ngot:\n{got if got is not None else f'nothing in {TIMEOUT} s'}")
        print(f"-- shrunk ({ss} reference steps):\n{ssrc}want:\n{sw}")
    if fails:
        print(f"\nfuzz_net: {len(fails)} of {ran} programs failed ({skipped} past the reference's budget, not run)")
        sys.exit(1)
    print(f"fuzz_net: OK ({ran} random programs print the reference's answers on the net and compiled, the slowest in {slowest[0]:.1f} s of the {TIMEOUT} s allowed; {skipped} past the reference's budget, not run)")


if __name__ == "__main__":
    main()
