#!/usr/bin/env python3
"""Random programs over DATA: lists, trees, a sum type, arrays, strings and floats.

fuzz_net.py's programs are numbers and functions; the compiler's harder half is what it does with data -- loops over
lists and trees, in-place array updates, floats kept unboxed -- and this holds that to the same reference, with the
same two runs (the net alone, and compiled) and the same shrinking.  Every main is a number, so an answer is one
line whatever it was computed through.  Every recursion counts down or walks a finite value.

usage: fuzz_data.py <lin-binary> [count] [seed]          (default 60 programs, seed 1)
"""
import math
import random

import fuzz_net
from fuzz_net import N, Out, OPS, CMPS, wrap

I, R, L, T, P, V, S, F = "I", "R", "L", "T", "P", "V", "S", "F"
DATA = (L, T, P, V, S, R)
HEADER = ("(datatype (Tr a) (tleaf) (tnode (v a) (l Tr a) (r Tr a)))\n"
          "(datatype Sh (sa (x num)) (sb (x num) (y num)) (sc))\n")
FOPS = ["fadd", "fsub", "fmul", "fdiv", "fmin", "fmax"]
ALEN = 8


# ---- terms: fuzz_net's, and "call" (a named head applied) and "match" (arms of (constructor, binders, body))
base_lin = N.lin


def lin(self):
    k, v, s = self.k, self.v, self.s
    if k == "call":
        return "(" + " ".join([v] + [x.lin() for x in s]) + ")" if s else v
    if k == "flit":
        return repr(v)
    if k == "str":
        return '"' + v + '"'
    if k == "match":
        arms = " ".join(f"({c} {b.lin()})" if not xs else f"(({c} {' '.join(xs)}) {b.lin()})"
                        for (c, xs), b in zip(v, s[1:]))
        return f"(match {s[0].lin()} {arms})"
    return base_lin(self)


N.lin = lin


def finite(x):
    if not math.isfinite(x) or abs(x) > 1e15:       # past what f2i and the arithmetic agree on by construction
        raise Out()
    return x


class Eval(fuzz_net.Eval):
    def ev(self, e, env):
        try:
            return self.ev1(e, env)
        except IndexError:                  # (a shrink can take an index past its array: not a program then)
            raise Out()

    def ev1(self, e, env):
        k, s = e.k, e.s
        if k not in ("call", "flit", "str", "match"):
            return super().ev(e, env)
        self.steps += 1
        if self.steps > self.budget:
            raise Out()
        if k == "flit":
            return e.v
        if k == "str":
            v = ("nil",)
            for c in reversed(e.v):
                v = ("cons", lambda c=c: ord(c), lambda v=v: v)
            return v
        if k == "match":
            val = self.ev(s[0], env)
            for (c, xs), body in zip(e.v, s[1:]):
                if val[0] == c:
                    env2 = dict(env)
                    env2.update(zip(xs, val[1:]))
                    return self.ev(body, env2)
            raise ValueError("no arm")
        name = e.v
        if name in self.glob:                       # a program's definition: by need, argument by argument
            f = self.glob[name]()
            for a in s:
                _, x, body, cenv = f
                env2 = dict(cenv)
                env2[x] = self.thunk(a, env)
                f = self.ev(body, env2)
            return f
        if name in ("cons", "tnode", "sa", "sb", "nil", "tleaf", "sc"):   # (fields by need, as the net's)
            return (name,) + tuple(self.thunk(a, env) for a in s)
        a = [self.ev(x, env) for x in s]
        if name in FOPS:
            x, y = a
            if name == "fadd": return finite(x + y)
            if name == "fsub": return finite(x - y)
            if name == "fmul": return finite(x * y)
            if name == "fdiv": return 0.0 if y == 0 else finite(x / y)
            if x == y: raise Out()                  # (which zero min and max give is not the language's to say)
            return min(x, y) if name == "fmin" else max(x, y)
        if name == "fsqrt": return math.sqrt(a[0]) if a[0] > 0 else 0.0
        if name == "ffloor": return float(math.floor(a[0]))
        if name == "i2f": return finite(float(a[0]))
        if name == "f2i": return wrap(math.floor(a[0]))
        if name == "flt": return a[0] < a[1]
        if name == "array": return (a[1],) * a[0]
        if name == "aget": return a[0][a[1]]
        if name == "aset": return a[0][:a[1]] + (a[2],) + a[0][a[1] + 1:]
        if name == "apush": return a[0] + (a[1],)
        if name == "alen": return len(a[0])
        raise ValueError(name)


def call(t, name, *args):
    return N("call", t, name, list(args))


def var(t, x):
    return N("var", t, x)


def lit(n):
    return N("lit", I, n)


def lam(params, body):
    for x in reversed(params):
        body = N("lam", None, x, [body])
    return body


class Gen:
    def __init__(self, r):
        self.r, self.n, self.defs = r, 0, []        # defs: (name, body, parameter types, result type)

    def fresh(self, b="v"):
        self.n += 1
        return f"{b}{self.n}"

    def pick(self, env, t):
        vs = [x for x, ty in env if ty == t]
        return var(t, self.r.choice(vs)) if vs and self.r.random() < 0.75 else None

    def index(self, env, d):
        return N("op", I, "band", [self.gen(I, env, d), lit(ALEN - 1)])

    def cond(self, env, d):
        if d > 0 and self.r.random() < 0.2:
            return call(None, "flt", self.gen(R, env, d - 1), self.gen(R, env, d - 1))
        return N("cmp", None, self.r.choice(CMPS), [self.gen(I, env, d - 1), self.gen(I, env, d - 1)])

    def gen(self, t, env, d):
        """a term of type t"""
        r = self.r
        if d <= 0 or r.random() < 0.2:
            return self.pick(env, t) or self.leaf(t)
        c = r.random()
        if c < 0.12:
            return N("if", t, None, [self.cond(env, d), self.gen(t, env, d - 1), self.gen(t, env, d - 1)])
        if c < 0.24:
            bt = r.choice([I, t, r.choice(DATA)])
            x = self.fresh()
            return N("let", t, x, [self.gen(bt, env, d - 1), self.gen(t, env + [(x, bt)], d - 1)])
        if c < 0.45:
            fs = [f for f in self.defs if f[3] == t]
            if fs:
                name, _, ps, _ = r.choice(fs)
                return call(t, name, *[self.arg(p, env, d - 1) for p in ps])
        if c < 0.55:
            return self.match(t, env, d)
        if t == I:
            return self.num(env, d)
        if t == R:
            if c < 0.7:
                return call(R, "i2f", self.gen(I, env, d - 1))
            if c < 0.8:
                return call(R, r.choice(["fsqrt", "ffloor"]), self.gen(R, env, d - 1))
            return call(R, r.choice(FOPS), self.gen(R, env, d - 1), self.gen(R, env, d - 1))
        if t == L:
            return call(L, "cons", self.gen(I, env, d - 1), self.gen(L, env, d - 1))
        if t == T:
            return call(T, "tnode", self.gen(I, env, d - 1), self.gen(T, env, d - 1), self.gen(T, env, d - 1))
        if t == P:
            if c < 0.8:
                return call(P, "sa", self.gen(I, env, d - 1))
            return call(P, "sb", self.gen(I, env, d - 1), self.gen(I, env, d - 1))
        if t == V:
            if c < 0.85:
                return call(V, "aset", self.gen(V, env, d - 1), self.index(env, d - 1), self.gen(I, env, d - 1))
            return call(V, "apush", self.gen(V, env, d - 1), self.gen(I, env, d - 1))
        return self.leaf(t)

    def arg(self, p, env, d):
        if p == "count":
            return N("op", I, "band", [self.gen(I, env, d), lit(7)])
        if p == F:
            x = self.fresh("x")
            return N("lam", F, x, [self.gen(I, env + [(x, I)], max(d, 1))])
        return self.gen(p, env, d)

    def leaf(self, t):
        r = self.r
        if t == I: return lit(r.randint(-4, 12))
        if t == R: return N("flit", R, r.choice([0.0, 0.5, 1.0, 2.5, -1.5, 3.25, 10.0]))
        if t == L: return call(L, "nil")
        if t == T: return call(T, "tleaf")
        if t == P: return call(P, "sc")
        if t == V: return call(V, "array", lit(ALEN), lit(r.randint(0, 5)))
        return N("str", S, "".join(r.choice("abcxyz") for _ in range(r.randint(0, 4))))

    def num(self, env, d):
        r = self.r
        c = r.random()
        if c < 0.55:
            return N("op", I, r.choice(OPS), [self.gen(I, env, d - 1), self.gen(I, env, d - 1)])
        if c < 0.65:
            return call(I, "f2i", self.gen(R, env, d - 1))
        if c < 0.75:
            return call(I, "aget", self.gen(V, env, d - 1), self.index(env, d - 1))
        if c < 0.80:
            return call(I, "alen", self.gen(V, env, d - 1))
        return self.match(I, env, d)

    def match(self, t, env, d):
        r = self.r
        on = r.choice([L, L, T, P, S])
        arm = lambda bound: self.gen(t, env + bound, d - 1)
        if on in (L, S):
            h, tl = self.fresh("h"), self.fresh("t")
            return N("match", t, [("cons", [h, tl]), ("nil", [])], [self.gen(on, env, d - 1), arm([(h, I), (tl, on)]), arm([])])
        if on == T:
            v, a, b = self.fresh("v"), self.fresh("a"), self.fresh("b")
            return N("match", t, [("tleaf", []), ("tnode", [v, a, b])], [self.gen(T, env, d - 1), arm([]), arm([(v, I), (a, T), (b, T)])])
        x, y, z = self.fresh("x"), self.fresh("y"), self.fresh("z")
        return N("match", t, [("sa", [x]), ("sb", [y, z]), ("sc", [])],
                 [self.gen(P, env, d - 1), arm([(x, I)]), arm([(y, I), (z, I)]), arm([])])

    # ---- recursive definitions
    def define(self):
        r = self.r
        name = self.fresh("r")
        kind = r.choice(["build", "fold", "map", "grow", "walk", "writes", "floats"])
        n_1 = lambda: N("op", I, "sub", [var(I, "n"), lit(1)])
        stop = lambda: N("cmp", None, "leq", [var(I, "n"), lit(0)])
        h, tl = "h", "t"
        over = lambda l, nil, cons, t: N("match", t, [("nil", []), ("cons", [h, tl])], [l, nil, cons])
        if kind == "build":      # (r n) -> a list
            ps, res = ["count"], L
            body = lam(["n"], N("if", L, None, [stop(), call(L, "nil"),
                                                call(L, "cons", self.gen(I, [("n", I)], 2), call(L, name, n_1()))]))
        elif kind == "fold":     # (r l a) -> a number
            ps, res = [L, I], I
            body = lam(["l", "a"], over(var(L, "l"), var(I, "a"),
                                        call(I, name, var(L, tl), self.gen(I, [("a", I), (h, I)], 2)), I))
        elif kind == "map":      # (r f l) -> a list
            ps, res = [F, L], L
            body = lam(["f", "l"], over(var(L, "l"), call(L, "nil"),
                                        call(L, "cons", N("app", I, None, [var(F, "f"), var(I, h)]),
                                             call(L, name, var(F, "f"), var(L, tl))), L))
        elif kind == "grow":     # (r n k) -> a tree
            ps, res = ["count", I], T
            k2 = self.gen(I, [("n", I), ("k", I)], 1)
            body = lam(["n", "k"], N("if", T, None, [stop(), call(T, "tleaf"),
                                                     call(T, "tnode", var(I, "k"), call(T, name, n_1(), k2),
                                                          call(T, name, N("op", I, "sub", [var(I, "n"), lit(2)]), var(I, "k")))]))
        elif kind == "walk":     # (r t) -> a number
            ps, res = [T], I
            op = r.choice(["add", "sub", "bxor"])
            body = lam(["t"], N("match", I, [("tleaf", []), ("tnode", ["v", "a", "b"])], [
                var(T, "t"), self.leaf(I),
                N("op", I, op, [self.gen(I, [("v", I)], 2), N("op", I, "add", [call(I, name, var(T, "a")), call(I, name, var(T, "b"))])])]))
        elif kind == "writes":   # (r n v) -> the array, written n times
            ps, res = ["count", V], V
            env = [("n", I), ("v", V)]
            body = lam(["n", "v"], N("if", V, None, [stop(), var(V, "v"), call(V, name, n_1(), call(V, "aset", var(V, "v"), self.index(env, 1), self.gen(I, env, 2)))]))
        else:                    # (r n x) -> a float
            ps, res = ["count", R], R
            env = [("n", I), ("x", R)]
            step = call(R, r.choice(["fadd", "fsub", "fdiv", "fmin", "fmax"]), var(R, "x"), self.gen(R, env, 2))
            body = lam(["n", "x"], N("if", R, None, [stop(), var(R, "x"), call(R, name, n_1(), step)]))
        self.defs.append((name, body, ps, res))

    def consume(self, t, e):
        """a main is a number: fold what it computed down to one"""
        if t == I:
            return e
        if t == R:
            return call(I, "f2i", call(R, "fmul", e, N("flit", R, 16.0)))
        if t in (L, S):
            return call(I, "sumlist", e, lit(0))
        if t == T:
            return call(I, "sumtree", e)
        if t == P:
            return N("match", I, [("sa", ["x"]), ("sb", ["y", "z"]), ("sc", [])],
                     [e, var(I, "x"), N("op", I, "sub", [var(I, "y"), var(I, "z")]), lit(-1)])
        return call(I, "sumarr", e, lit(0), lit(0))


def helpers():
    ml = lambda l, nil, cons: N("match", I, [("nil", []), ("cons", ["h", "t"])], [l, nil, cons])
    horner = lambda a, x: N("op", I, "add", [N("op", I, "mul", [a, lit(31)]), x])   # (order matters: a swap shows)
    return [
        ("sumlist", lam(["l", "a"], ml(var(L, "l"), var(I, "a"), call(I, "sumlist", var(L, "t"), horner(var(I, "a"), var(I, "h")))))),
        ("sumtree", lam(["t"], N("match", I, [("tleaf", []), ("tnode", ["v", "a", "b"])], [
            var(T, "t"), lit(1), horner(horner(call(I, "sumtree", var(T, "a")), var(I, "v")), call(I, "sumtree", var(T, "b")))]))),
        ("sumarr", lam(["v", "i", "a"], N("if", I, None, [N("cmp", None, "geq", [var(I, "i"), call(I, "alen", var(V, "v"))]), var(I, "a"),
            call(I, "sumarr", var(V, "v"), N("op", I, "add", [var(I, "i"), lit(1)]), horner(var(I, "a"), call(I, "aget", var(V, "v"), var(I, "i"))))]))),
    ]


def program(r):
    g = Gen(r)
    for _ in range(r.randint(2, 4)):
        g.define()
    mains = []
    for _ in range(r.randint(1, 3)):
        t = r.choice([I, I, R, L, T, P, V])
        mains.append(g.consume(t, g.gen(t, [], 4)))
    for name, _, ps, res in g.defs[:2]:          # every definition's result observed at least once
        mains.append(g.consume(res, call(res, name, *[g.arg(p, [], 2) for p in ps])))
    return helpers() + [(n, b) for n, b, _, _ in g.defs], mains


def source(defs, mains):
    return HEADER + "".join(f"(define {n} {b.lin()})\n" for n, b in defs) + "".join(m.lin() + "\n" for m in mains)


fuzz_net.Eval, fuzz_net.program, fuzz_net.source = Eval, program, source

if __name__ == "__main__":
    fuzz_net.main()
