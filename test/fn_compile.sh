#!/usr/bin/env bash
# ================================================================================
# The function compiler (std/drivers/fn.c) computes what the net computes.
# --------------------------------------------------------------------------------
# Each program runs twice: with the std (fn loaded, so a recursive integer function is
# compiled to C from its own net and the call folded) and with LIN_FN_OFF=1 (the same
# std, the compiler refusing every call), and the answers must be identical.  The
# compiled run must also have COMPILED (LIN_FN_DEBUG reports the fold), so a driver
# that silently declined everything cannot pass.
# usage: test/fn_compile.sh [LIN_BIN] [LIN_STD_DIR]
# ================================================================================
. "$(dirname "$0")/common.sh"
lin_test_env "${1:-}" "${2:-}" || exit 1
TMP=$(mktemp -d); trap 'rm -rf "$TMP"' EXIT
export LIN_NATIVE_CACHE="$TMP/cache"
pass=0; fail=0
# left <file> -> how many blocks a run left unfreed (LIN_FN_STATS: what the compiled units built less what they freed)
left() { LIN_FN_STATS=1 timeout 300 "$LIN_BIN" -t 1 "$1" 2>&1 >/dev/null | sed -n 's/^lin: blocks of [0-9]* words: \([0-9]*\) built, \([0-9]*\) freed/\1 \2/p' | awk '{b+=$1; f+=$2} END {print b-f}'; }
prog() {   # name, program text, expected
  printf '%s\n' "$2" > "$TMP/$1.lin"
  a=$(timeout 300 "$LIN_BIN" "$TMP/$1.lin" 2>/dev/null)
  b=$(LIN_FN_OFF=1 timeout 300 "$LIN_BIN" "$TMP/$1.lin" 2>/dev/null)
  folded=$(LIN_FN_DEBUG=1 timeout 300 "$LIN_BIN" "$TMP/$1.lin" 2>&1 >/dev/null | grep -c "folded a call")
  if [ "$a" = "=> $3" ] && [ "$b" = "$a" ] && [ "$folded" -ge 1 ]; then pass=$((pass+1))
  else fail=$((fail+1)); echo "FAIL $1: compiled '$a', net '$b', want '=> $3', folds $folded"; fi
}
prog fib '(define fib (\n (if (lt n 2) n (add (fib (sub n 1)) (fib (sub n 2))))))
(fib 10)' 55
prog sumto '(define sumto (\n (\acc (if (is_zero n) acc (sumto (pred n) (add acc n))))))
(sumto 12 0)' 78
prog gcd '(define gcd (\a (\b (if (eq b 0) a (gcd b (mod a b))))))
(gcd 1071 462)' 21
prog neg '(define f (\n (if (lt n 0) (mul n -1) (sub 0 (f (sub 0 n))))))
(f 7)' -7
prog pow '(define p (\b (\e (if (eq e 0) 1 (mul b (p b (sub e 1)))))))
(p 3 5)' 243
prog wrap '(define w (\n (if (eq n 0) 9223372036854775807 (add (w (sub n 1)) 1))))
(w 1)' -9223372036854775808
prog ifl '(define c (\n (ifl (leq n 1) (\_ 0) (\_ (add 1 (c (ifl (eq (mod n 2) 0) (\_ (div n 2)) (\_ (add (mul 3 n) 1)))))))))
(c 6)' 8
prog calls '(define steps (\n (\acc (if (leq n 1) acc (steps (if (eq (mod n 2) 0) (div n 2) (add (mul 3 n) 1)) (add acc 1))))))
(define best (\i (\m (if (eq i 0) m (best (sub i 1) (if (gt (steps i 0) m) (steps i 0) m))))))
(best 7 0)' 16
# DATA: constructors and `match` compile too -- a datatype's values become words and blocks in C, a match a switch
prog bintree '(datatype Tree (leaf) (node l r))
(define make (\d (if (eq d 0) leaf (node (make (sub d 1)) (make (sub d 1))))))
(define check (\t (match t (leaf 1) ((node l r) (add 1 (add (check l) (check r)))))))
(check (make 6))' 127
prog bst '(datatype T (tip) (bin k l r))
(define ins (\x (\t (match t (tip (bin x tip tip)) ((bin k l r) (if (lt x k) (bin k (ins x l) r) (bin k l (ins x r))))))))
(define build (\i (\t (if (eq i 0) t (build (sub i 1) (ins (mod (mul i 37) 101) t))))))
(define walk (\t (\d (match t (tip 0) ((bin k l r) (add (mul k d) (add (walk l (add d 1)) (walk r (add d 1)))))))))
(walk (build 30 tip) 1)' 7600
# STRUCTURE RESULTS: a call whose value is data is built back into the net from the unit's arena, field kinds
# inferred (numbers, booleans, other datatypes) and shared blocks kept shared
prog dresult '(datatype L (ln) (lc h t))
(define upto (\n (if (eq n 0) ln (lc n (upto (sub n 1))))))
(upto 3)' '(lc 3 (lc 2 (lc 1 ln)))'
prog dmixed '(datatype (P a b) (pr (x a) (y b)))
(datatype (L a) (ln) (lc (h a) (t L a)))
(define pairs (\n (if (eq n 0) ln (lc (pr n (eq (mod n 2) 0)) (pairs (sub n 1))))))
(pairs 2)' '(lc (pr 2 true) (lc (pr 1 false) ln))'
prog dshared '(datatype T (lf) (nd l r))
(define full (\n (if (eq n 0) lf (let ((t (full (sub n 1)))) (nd t t)))))
(full 2)' '(nd (nd lf lf) (nd lf lf))'
prog dhigher '(datatype L (ln) (lc h t))
(define upto (\n (if (eq n 0) ln (lc n (upto (sub n 1))))))
(define lmap (\f (\s (match s (ln ln) ((lc h t) (lc (f h) (lmap f t)))))))
(lmap (\x (mul x 10)) (upto 3))' '(lc 30 (lc 20 (lc 10 ln)))'
# a closure capturing a parameter of the function that builds it: lifted into the specialised copy's parameters
prog lifted '(datatype L (ln) (lc h t))
(define upto (\n (if (eq n 0) ln (lc n (upto (sub n 1))))))
(define lmap (\f (\s (match s (ln ln) ((lc h t) (lc (f h) (lmap f t)))))))
(define lsum (\s (\a (match s (ln a) ((lc h t) (lsum t (add a h)))))))
(define go (\k (\acc (if (eq k 0) acc (go (sub k 1) (add acc (lsum (lmap (\x (mul x k)) (upto 10)) 0)))))))
(go 5 0)' 825
# STRINGS and other cell-encoded lists: the cell encoding is a datatype to the compiler (a block per cell)
prog strlen '(str_length "hello, world")' 12
prog strbuild '(define rep (\n (\acc (if (eq n 0) acc (rep (sub n 1) (cons 97 acc))))))
(str_length (str_concat (rep 30 nil) (rep 20 nil)))' 50
prog strmap '(define up (\s (if (str_is_empty s) s (cons (if (and (geq (head s) 97) (leq (head s) 122)) (sub (head s) 32) (head s)) (up (tail s))))))
(up "hello world")' '"HELLO WORLD"'
prog strint '(str_parse_int "90210")' 90210
# lists of lists, and a Seq of Seqs: a constructor field of the datatype's parameter holds a number in the inner
# values and a list in the outer, so the analysis follows each value's parameters (list(list(num))), not one shape
# per field -- built, taken apart with nested patterns, rebuilt, summed, all in one unit
prog nestedlist '(define mk (\k (\a (if (eq k 0) a (mk (sub k 1) (cons (cons k (cons (mul k 2) nil)) a))))))
(define sp (\l (\acc (match l (nil acc) ((cons (cons x (cons y _)) rest) (sp rest (add acc (add x y)))) ((cons _ rest) (sp rest acc))))))
(sp (mk 50 nil) 0)' 3825
prog nestedrebuild '(define mk (\k (\a (if (eq k 0) a (mk (sub k 1) (cons (cons k (cons (mul k 2) nil)) a))))))
(define sw (\l (match l (nil nil) ((cons (cons x (cons y _)) rest) (cons (cons y (cons x nil)) (sw rest))) ((cons _ rest) (sw rest)))))
(sw (mk 3 nil))' '[[2 1] [4 2] [6 3]]'
prog seqofseq '(define grid (\n (\m (if (eq n 0) snil (scons (srange 0 m) (grid (sub n 1) m))))))
(define tot (\g (\acc (match g (snil acc) ((scons row rest) (tot rest (add acc (ssum row))))))))
(tot (grid 10 10) 0)' 450
# one library function at two shapes (`nth` on a list of lists and on the lists in it): a version per shape
prog twoshapes '(define pts (cons (cons 1 (cons 2 nil)) (cons (cons 3 (cons 4 nil)) nil)))
(define g (\i (nth 1 (nth i pts))))
(define go (\k (\acc (if (eq k 0) acc (go (sub k 1) (add acc (g (mod k 2))))))))
(go 1000 0)' 3000
for f in nestedlist nestedrebuild seqofseq twoshapes; do
  a=$(LIN_FN_POISON=1 timeout 120 "$LIN_BIN" "$TMP/$f.lin" 2>/dev/null); b=$(LIN_FN_OFF=1 timeout 120 "$LIN_BIN" "$TMP/$f.lin" 2>/dev/null)
  if [ "$a" = "$b" ]; then pass=$((pass+1)); else fail=$((fail+1)); echo "FAIL $f poisoned: '$a' vs net '$b'"; fi
done
# MEMORY: a block a match consumes and nothing else holds goes back to the allocator, so a loop that builds and
# consumes a list each round runs in the memory of one list (measured: 200M cells in 12 MB)
prog freed '(datatype L (ln) (lc h t))
(define upto (\n (if (eq n 0) ln (lc n (upto (sub n 1))))))
(define lsum (\s (\a (match s (ln a) ((lc h t) (lsum t (add a h)))))))
(define go (\k (\acc (if (eq k 0) acc (go (sub k 1) (add acc (lsum (upto 100) 0)))))))
(go 20 0)' 101000
# ...but a block stored twice (node t t) is shared, and is neither freed nor rebuilt in place
prog sharedfree '(datatype T (lf) (nd l r))
(define full (\n (if (eq n 0) lf (let ((t (full (sub n 1)))) (nd t t)))))
(define cnt (\t (match t (lf 1) ((nd l r) (add (cnt l) (cnt r))))))
(cnt (full 10))' 1024
# a function that may not look at its data argument (lazy in Lin, strict in C): still the net's answer
prog lazydata '(datatype S (snil) (scons h t))
(define upto (\n (if (eq n 0) snil (scons n (upto (sub n 1))))))
(define take_sum (\k (\s (if (eq k 0) 0 (match s (snil 0) ((scons h t) (add h (take_sum (sub k 1) t))))))))
(take_sum 5 (upto 100))' 490
# an INFINITE structure, of which a lazy program uses a part: the compiled unit's guard abandons the call and the
# net computes it -- the answer, not a hang
printf '%s\n' '(datatype S (snil) (scons h t))
(define from (\n (scons n (from (add n 1)))))
(define take_sum (\k (\s (if (eq k 0) 0 (match s (snil 0) ((scons h t) (add h (take_sum (sub k 1) t))))))))
(take_sum 5 (from 1))' > "$TMP/inf.lin"
got=$(timeout 120 "$LIN_BIN" "$TMP/inf.lin" 2>/dev/null); guard=$(LIN_FN_DEBUG=1 timeout 120 "$LIN_BIN" "$TMP/inf.lin" 2>&1 >/dev/null | grep -c "guard fired")
if [ "$got" = "=> 15" ] && [ "$guard" -ge 1 ]; then pass=$((pass+1)); else fail=$((fail+1)); echo "FAIL infinite: got '$got', guard fired $guard time(s)"; fi

# FLOATS are checked against known values only: float operations are FFI calls with no pure-Lin fallback yet,
# so the net alone cannot be the reference for them (it mis-reduces an undispatched float closure).
progc() {
  printf '%s\n' "$2" > "$TMP/$1.lin"
  a=$(timeout 300 "$LIN_BIN" "$TMP/$1.lin" 2>/dev/null)
  folded=$(LIN_FN_DEBUG=1 timeout 300 "$LIN_BIN" "$TMP/$1.lin" 2>&1 >/dev/null | grep -c "folded a call")
  if [ "$a" = "=> $3" ] && [ "$folded" -ge 1 ]; then pass=$((pass+1)); else fail=$((fail+1)); echo "FAIL $1: compiled '$a', want '=> $3', folds $folded"; fi
}
progc float '(define it (\cr (\ci (\zr (\zi (\k (if (eq k 0) 0 (if (flt 4.0 (fadd (fmul zr zr) (fmul zi zi))) k
  (it cr ci (fadd (fsub (fmul zr zr) (fmul zi zi)) cr) (fadd (fmul 2.0 (fmul zr zi)) ci) (sub k 1))))))))))
(it 0.3 0.6 0.0 0.0 8)' 0
progc floatres '(define h (\x (\k (if (eq k 0) x (h (fmul x 1.5) (sub k 1))))))
(ffloor (h 2.0 4))' 10
# Parallel compiled code (an operation whose two operands both recurse runs them on two threads) must answer
# exactly what one thread does, for every width.
printf '%s\n' '(define fib (\n (if (lt n 2) n (add (fib (sub n 1)) (fib (sub n 2))))))' '(fib 32)' > "$TMP/par.lin"
w1=$(timeout 120 "$LIN_BIN" -t 1 "$TMP/par.lin" 2>/dev/null)
for t in 2 3 8; do
  wt=$(timeout 120 "$LIN_BIN" -t $t "$TMP/par.lin" 2>/dev/null)
  if [ "$wt" = "=> 2178309" ] && [ "$wt" = "$w1" ]; then pass=$((pass+1)); else fail=$((fail+1)); echo "FAIL parallel -t $t: '$wt' vs -t 1 '$w1'"; fi
done
# Parallel REDUCTIONS (a loop folding an associative op, or a max written as a conditional) must answer what
# the sequential loop does at every width, and must have been recognised as reductions.
printf '%s\n' '(define go (\i (\acc (if (eq i 0) acc (go (sub i 1) (add acc (mod (mul i i) 7)))))))' '(go 100000 0)' > "$TMP/red.lin"
printf '%s\n' '(define st (\n (\a (if (leq n 1) a (st (if (eq (band n 1) 0) (shr n 1) (add (mul 3 n) 1)) (add a 1))))))' \
  '(define best (\i (\m (if (eq i 0) m (best (sub i 1) ((\s (if (gt s m) s m)) (st i 0)))))))' '(best 20000 0)' > "$TMP/max.lin"
for f in red max; do
  r1=$(timeout 120 "$LIN_BIN" -t 1 "$TMP/$f.lin" 2>/dev/null); r8=$(timeout 120 "$LIN_BIN" -t 8 "$TMP/$f.lin" 2>/dev/null)
  red=$(LIN_FN_DEBUG=1 timeout 120 "$LIN_BIN" -t 8 "$TMP/$f.lin" 2>&1 >/dev/null | grep -c "parallel reduction")
  if [ -n "$r1" ] && [ "$r1" = "$r8" ] && [ "$red" -ge 1 ]; then pass=$((pass+1)); else fail=$((fail+1)); echo "FAIL reduction $f: -t 1 '$r1' -t 8 '$r8' recognised $red"; fi
done
[ "$(timeout 120 "$LIN_BIN" "$TMP/red.lin" 2>/dev/null)" = "=> 200003" ] && pass=$((pass+1)) || { fail=$((fail+1)); echo "FAIL reduction value"; }
[ "$(timeout 120 "$LIN_BIN" "$TMP/max.lin" 2>/dev/null)" = "=> 278" ] && pass=$((pass+1)) || { fail=$((fail+1)); echo "FAIL max-reduction value"; }
sites=$(LIN_FN_DEBUG=1 timeout 120 "$LIN_BIN" "$TMP/par.lin" 2>&1 >/dev/null | grep -c "1 parallel site")
[ "$sites" -ge 1 ] && pass=$((pass+1)) || { fail=$((fail+1)); echo "FAIL the tree recursion was not compiled with a parallel site"; }
# ONE block given to several calls that each take it apart is not theirs to free: with the term left unshrunk
# the three selectors below share one list, and each must leave it whole for the next.
printf '%s\n' '(v3y (v3scale 2.0 (vec3 1.0 2.0 3.0)))' > "$TMP/shared.lin"
[ "$(LIN_NO_SHRINK=1 timeout 120 "$LIN_BIN" "$TMP/shared.lin" 2>/dev/null)" = "=> 4" ] && pass=$((pass+1)) || { fail=$((fail+1)); echo "FAIL a shared block was consumed"; }
# DESTINATION PASSING (lists kept cells for the form's check: as vectors, the builders push instead -- the
# answers are checked either way): a recursion that builds a cell around its own call is a loop, so a list far deeper than
# any stack is mapped, filtered and appended -- and the answers are what the short lists give.
printf '%s\n' '(ssum (sfilter (\x (eq (mod x 3) 0)) (smap (\x (add x 1)) (sappend (srange 0 3000000) (srange 0 3000000)))))' \
  '(slength (stake 2500000 (srange 0 3000000)))' '(ssum (smap (\x (mul x 2)) (srange 0 10)))' > "$TMP/dp.lin"
dp=$(timeout 120 "$LIN_BIN" "$TMP/dp.lin" 2>/dev/null | tr '\n' ' ')
[ "$dp" = "=> 3000003000000 => 2500000 => 90 " ] && pass=$((pass+1)) || { fail=$((fail+1)); echo "FAIL destination passing: '$dp'"; }
dn=$(LIN_FN_NOFLAT=1 LIN_FN_DEBUG=2 timeout 120 "$LIN_BIN" "$TMP/dp.lin" 2>&1 >/dev/null | grep -c "_d(int64_t \*dst")
[ "$dn" -ge 1 ] && pass=$((pass+1)) || { fail=$((fail+1)); echo "FAIL no destination-passing form was written"; }
# A CAPTURED VARIABLE is held by the inner function for every step of its loop: in the n-body benchmark the list
# of bodies is read by each body's update while the map over that same list runs, so the map must not rebuild
# in it and the fold must not free it.  (It did both: bodies saw their neighbours' new positions, and the unit
# crashed.)  The answer after 1,000 steps is the one the C program gives.
sed 's/(run 200000 /(run 1000 /' "$ROOT/bench/nbody.lin" > "$TMP/cap.lin"
cap=$(timeout 120 "$LIN_BIN" "$TMP/cap.lin" 2>/dev/null)
[ "$cap" = "=> -169301064" ] && pass=$((pass+1)) || { fail=$((fail+1)); echo "FAIL a captured list was taken apart: n-body after 1,000 steps is '$cap'"; }
# ...and the list each step was computed from is released once the step is built (the eraser, in compiled code):
# a thousand steps leave what the last one holds, five bodies in a list.
cl=$(left "$TMP/cap.lin")
[ -n "$cl" ] && [ "$cl" -le 20 ] && pass=$((pass+1)) || { fail=$((fail+1)); echo "FAIL n-body: $cl blocks left unfreed"; }
# ...and dropping keeps a long run in a few blocks: thirty million steps of a two-body state allocate what one
# step does (kept, they would be gigabytes; the unit's memory guard must not fire).
printf '%s\n' '(datatype P (p (x num) (v num)))' \
  '(define nudge (\\b (\\o (match b ((p x v) (match o ((p ox ov) (p x (add v (sub ox x))))))))))' \
  '(define step (\\bs (smap (\\b (match (sfoldl nudge b bs) ((p x v) (p (add x v) v)))) bs)))' \
  '(define run (\\n (\\bs (if (eq n 0) bs (run (sub n 1) (step bs))))))' \
  '(define total (\\bs (sfoldl (\\a (\\b (match b ((p x v) (add a (band (add x v) 255)))))) 0 bs)))' \
  '(total (run 30000000 (scons (p 0 0) (scons (p 7 1) snil))))' > "$TMP/long.lin"
lg=$(LIN_FN_DEBUG=1 timeout 300 "$LIN_BIN" "$TMP/long.lin" 2>"$TMP/long.err")
[ -n "$lg" ] && ! grep -q "guard fired" "$TMP/long.err" && pass=$((pass+1)) || { fail=$((fail+1)); echo "FAIL a long stepping loop did not stay in bounded memory: '$lg'"; }
# A FUNCTION WHOSE BODY IS A LITERAL is a function: `(\i 7)` is three lambdas deep, as a numeral's last cell is,
# and read as data it was passed in as a list and then applied.
printf '%s\n' '(ssum (smap (\i 7) (srange 0 5)))' > "$TMP/lit.lin"
lit=$(LIN_FN_DEBUG=1 timeout 120 "$LIN_BIN" "$TMP/lit.lin" 2>"$TMP/lit.err")
[ "$lit" = "=> 35" ] && ! grep -q declined "$TMP/lit.err" && pass=$((pass+1)) || { fail=$((fail+1)); echo "FAIL a literal-bodied function: '$lit'"; }
# TWO CLOSURES OF ONE LAMBDA with different captured values are two functions.  (After a speculative read failed,
# a function's number was given to another, and a remembered value still named the first: the four nested maps
# below became two, each defined by the other.)  And a captured value is COMPUTED ONCE, as the net shares it:
# the captured list is a parameter of the loop, not an expression evaluated at every step.
printf '%s\n' '(define row (\i (\u (\acc (match u (snil acc) ((scons h t) (row i t (add acc (mul i h)))))))))' \
  '(define av (\n (\u (smap (\i (row i u 0)) (srange 0 n)))))' '(define atav (\n (\u (av n (av n u)))))' \
  '(ssum (atav 3 (atav 3 (srange 0 3))))' > "$TMP/nest.lin"
nest=$(LIN_FN_DEBUG=1 timeout 120 "$LIN_BIN" "$TMP/nest.lin" 2>"$TMP/nest.err")
[ "$nest" = "=> 243" ] && pass=$((pass+1)) || { fail=$((fail+1)); echo "FAIL nested closures of one lambda: '$nest'"; }
grep -q "computed once" "$TMP/nest.err" && pass=$((pass+1)) || { fail=$((fail+1)); echo "FAIL a captured value was not made a parameter"; }
# A MAP IN PARALLEL: a loop that builds a list from a list, each cell by a call, does stretches of the list at
# once and joins them.  The list it builds must be the one a single thread builds -- same cells, same order --
# at every width, uneven splits included (a list of 1,003 over 3, 7 and 8 threads), and through a filter, which
# drops cells at the joins too.
printf '%s\n' '(define tri (\n (\a (if (eq n 0) a (tri (sub n 1) (add a n))))))' \
  '(define weigh (\s (\i (\a (match s (snil a) ((scons h t) (weigh t (add i 1) (add a (mul h i)))))))))' \
  '(weigh (smap (\x (tri (mod x 50) x)) (srange 0 1003)) 1 0)' \
  '(weigh (sfilter (\x (eq (mod (tri (mod x 7) 0) 2) 0)) (srange 0 1003)) 1 0)' > "$TMP/pm.lin"
pm1=$(timeout 120 "$LIN_BIN" -t 1 "$TMP/pm.lin" 2>/dev/null)
pmok=1; for t in 2 3 7 8; do [ "$(timeout 120 "$LIN_BIN" -t $t "$TMP/pm.lin" 2>/dev/null)" = "$pm1" ] || pmok=0; done
sed 's/(srange 0 1003)/(srange 0 40)/' "$TMP/pm.lin" > "$TMP/pms.lin"   # (the net's own answer, on a list it can walk in time)
pmn=$(LIN_FN_OFF=1 timeout 300 "$LIN_BIN" "$TMP/pms.lin" 2>/dev/null); pmc=$(timeout 120 "$LIN_BIN" -t 8 "$TMP/pms.lin" 2>/dev/null)
[ -n "$pm1" ] && [ "$pmok" = 1 ] && [ -n "$pmn" ] && [ "$pmc" = "$pmn" ] && pass=$((pass+1)) || { fail=$((fail+1)); echo "FAIL parallel map: -t 1 '$pm1' widths agree $pmok; short list compiled '$pmc' net '$pmn'"; }
# (the cells' forms are checked with lists kept cells: with LISTS AS VECTORS the map's list is a vector, and its
# elements are a loop of independent steps instead -- in parallel too)
pmd=$(LIN_FN_NOFLAT=1 LIN_FN_DEBUG=1 timeout 120 "$LIN_BIN" -t 4 "$TMP/pm.lin" 2>&1 >/dev/null | grep -c "maps its list in parallel")
[ "$pmd" -ge 1 ] && pass=$((pass+1)) || { fail=$((fail+1)); echo "FAIL no map was run in parallel"; }
pmv=$(LIN_FN_DEBUG=1 timeout 120 "$LIN_BIN" -t 4 "$TMP/pm.lin" 2>&1 >/dev/null | grep -c "run in parallel\|maps its list in parallel")
[ "$pmv" -ge 1 ] && pass=$((pass+1)) || { fail=$((fail+1)); echo "FAIL no map was run in parallel with lists as vectors"; }
# A FIELD DECLARED bool is a condition: taken out of a block and used by `if`, it is compiled, not left to the net.
printf '%s\n' '(datatype B (bb (n bool) (m num)))' \
  '(define h (\k (\a (if (eq k 0) a (h (sub k 1) (match a ((bb n m) (bb (not n) (add m 1)))))))))' \
  '(match (h 5 (bb true 0)) ((bb n m) (if n m 7)))' > "$TMP/bf.lin"
bf=$(LIN_FN_DEBUG=1 timeout 120 "$LIN_BIN" "$TMP/bf.lin" 2>"$TMP/bf.err")
[ "$bf" = "=> 7" ] && ! grep -q declined "$TMP/bf.err" && pass=$((pass+1)) || { fail=$((fail+1)); echo "FAIL a bool field: '$bf'"; }
# A FIELD ONLY PASSED ALONG has the shape its declared type says, so the value it holds can be read in -- a BigInt's
# magnitude a vector, read from the trie it is on the net into the block it is compiled.
printf '%s\n' '(datatype W (w (ac BigInt)))' \
  '(define t1 (\i (\st (if (eq i 0) 0 (t1 (sub i 1) (match st ((w ac) (w ac))))))))' '(t1 5 (w (bigint_of 3)))' > "$TMP/pa.lin"
pa=$(LIN_FN_DEBUG=1 timeout 120 "$LIN_BIN" "$TMP/pa.lin" 2>"$TMP/pa.err")
[ "$pa" = "=> 0" ] && ! grep -q "could not be read in\|crosses the unit" "$TMP/pa.err" && grep -q "read in [0-9.]* ms" "$TMP/pa.err" && pass=$((pass+1)) || { fail=$((fail+1)); echo "FAIL a field passed along: '$pa'"; }
# A VECTOR A UNIT RETURNS is built back as the trie it is on the net (std/array.lin's arr over tvals/tnode), its
# elements where the operations put them -- the unit is not compiled again with the operations as their meaning.
printf '%s\n' '(define bump (\a (\i (if (eq i (alen a)) a (bump (aset a i (add (aget a i) i)) (add i 1))))))' \
  '(bump (apush (array 40 3) 9) 0)' > "$TMP/vo.lin"
vo=$(LIN_FN_DEBUG=1 timeout 120 "$LIN_BIN" "$TMP/vo.lin" 2>"$TMP/vo.err")
case "$vo" in "=> (arr 41 1 (tnode (tvals 3 4 5 6 7 8 9 10 11"*"(tvals 35 36 37 38 39 40 41 42 49 "*) vok=1;; *) vok=0;; esac
[ "$vok" = 1 ] && ! grep -q "crosses the unit" "$TMP/vo.err" && pass=$((pass+1)) || { fail=$((fail+1)); echo "FAIL a vector read back: '${vo:0:120}'"; }
# A PARAMETER ONLY LENT is dropped where its path ends -- and one handed to a function that owns it is not (it is
# that function's to free: big_mul hands its `a` to itself, and dropping it too freed it twice).
printf '%s\n' '(define fact (\n (\a (if (eq n 0) a (fact (sub n 1) (big_mul_small a n))))))' \
  '(big_to_string (big_mul (fact 20 (big_of 1)) (fact 25 (big_of 1))))' > "$TMP/bm.lin"
bm=$(timeout 120 "$LIN_BIN" "$TMP/bm.lin" 2>/dev/null)
[ "$bm" = '=> "37737254063669622951147441236213760000000000"' ] && pass=$((pass+1)) || { fail=$((fail+1)); echo "FAIL big_mul: '$bm'"; }
sed 's/(digits 0 2000 1/(digits 0 600 1/' "$ROOT/bench/pidigits.lin" > "$TMP/pd.lin"
pd=$(LIN_FN_DEBUG=1 timeout 120 "$LIN_BIN" "$TMP/pd.lin" 2>"$TMP/pd.err"); pdl=$(left "$TMP/pd.lin")
[ "$pd" = "=> 127083" ] && ! grep -q "guard fired" "$TMP/pd.err" && [ -n "$pdl" ] && [ "$pdl" -le 1000 ] && pass=$((pass+1)) || { fail=$((fail+1)); echo "FAIL pidigits 600: '$pd', $pdl blocks left unfreed"; }
# REGULAR EXPRESSIONS compiled: a pattern built in the net is read in -- its Seqs of pieces and of ranges by
# the types it was declared at, as no single shape of `scons` can say -- and the matching loop runs as C.
# (A recursive predicate's result is a condition; a parameter-typed field may be taken apart as any datatype.)
printf '%s\n' '(define f (\r (\s (\n (if (eq n 0) 0 (add (re_count r s) (f r s (sub n 1))))))))' \
  '(f (regex "a[bc]+d|x[^a-c]y") "xxabcdyyabdaxbdxzy" 400)' > "$TMP/re.lin"
re=$(LIN_FN_DEBUG=1 timeout 120 "$LIN_BIN" "$TMP/re.lin" 2>"$TMP/re.err")
[ "$re" = "=> 1200" ] && grep -q "folded a call" "$TMP/re.err" && pass=$((pass+1)) || { fail=$((fail+1)); echo "FAIL a compiled regex loop: '$re'"; }
# A MATCH ON A CONDITIONAL with three or more arms, one of them a call of another recursive function: the branch
# is applied by one arm (a constructor takes it) before another takes the call apart -- still a branch.
printf '%s\n' '(datatype P (pp (a num) (r list num)))' \
  '(define sk (\s (\k (if (is_empty s) (pp k s) (if (eq (head s) 93) (pp k (tail s)) (sk (tail s) (add k 1)))))))' \
  '(define at (\s (if (eq (head s) 46) (pp 0 (tail s)) (if (eq (head s) 91) (sk (tail s) 0) (pp 1 (tail s))))))' \
  '(define cl (\s (\n (if (is_empty s) n (match (at s) ((pp a r) (cl r (add n a))))))))' '(cl "ab[d]x.[yy]z" 0)' > "$TMP/m3.lin"
m3=$(LIN_FN_DEBUG=1 timeout 120 "$LIN_BIN" "$TMP/m3.lin" 2>"$TMP/m3.err")
[ "$m3" = "=> 7" ] && ! grep -q declined "$TMP/m3.err" && pass=$((pass+1)) || { fail=$((fail+1)); echo "FAIL a match on a three-armed conditional: '$m3'"; }
# SUBSTITUTIONS chained: a pattern parsed, then a text rewritten around it, five times over -- one unit.
printf '%s\n' '(str_length (re_replace (regex "\\|[^|][^|]*\\|") "-" (re_replace (regex "<[^>]*>") "|" (re_replace (regex "a[NSt]|BY") "<2>" (re_replace (regex "aND|caN|Ha[DS]|WaS") "<3>" (re_replace (regex "tHa[Nt]") "<4>" "xtHaNtyaNDzHaDSaByBYk"))))))' > "$TMP/rs.lin"
rs=$(LIN_FN_DEBUG=1 timeout 120 "$LIN_BIN" "$TMP/rs.lin" 2>"$TMP/rs.err")
[ "$rs" = "=> 5" ] && grep -q "folded a call" "$TMP/rs.err" && pass=$((pass+1)) || { fail=$((fail+1)); echo "FAIL chained substitutions: '$rs'"; }
# INDEPENDENT LOOPS IN ONE EXPRESSION run side by side: two sums over one list, the list built once and handed
# to both tasks.
printf '%s\n' '(define mk (\n (\a (if (eq n 0) a (mk (sub n 1) (scons n a))))))' \
  '(define sq (\s (\t (match s (snil t) ((scons h r) (sq r (add t (mul h h))))))))' \
  '(define cu (\s (\t (match s (snil t) ((scons h r) (cu r (add t (mul h (mul h h)))))))))' \
  '(let ((l (mk 1000 snil))) (add (sq l 0) (cu l 0)))' > "$TMP/pe.lin"
pe=$(LIN_FN_DEBUG=1 timeout 120 "$LIN_BIN" "$TMP/pe.lin" 2>"$TMP/pe.err"); pe1=$(timeout 120 "$LIN_BIN" -t 1 "$TMP/pe.lin" 2>/dev/null)
[ "$pe" = "=> 250834083500" ] && [ "$pe1" = "$pe" ] && grep -q "[1-9][0-9]* parallel site" "$TMP/pe.err" && pass=$((pass+1)) || { fail=$((fail+1)); echo "FAIL independent loops in parallel: '$pe' '$pe1'"; }
# A LOOP STARTED EARLY: `cu` needs only the list, so it runs while `sq`'s result -- bound, being used twice -- is
# computed.
printf '%s\n' '(define mk (\n (\a (if (eq n 0) a (mk (sub n 1) (scons n a))))))' \
  '(define sq (\s (\t (match s (snil t) ((scons h r) (sq r (add t (mul h h))))))))' \
  '(define cu (\s (\t (match s (snil t) ((scons h r) (cu r (add t (mul h (mul h h)))))))))' \
  '(let ((l (mk 1000 snil))) (let ((a (sq l 0))) (add (add a a) (cu l 0))))' > "$TMP/pf.lin"
pf=$(LIN_FN_DEBUG=1 timeout 120 "$LIN_BIN" "$TMP/pf.lin" 2>"$TMP/pf.err"); pf1=$(timeout 120 "$LIN_BIN" -t 1 "$TMP/pf.lin" 2>/dev/null)
[ "$pf" = "=> 251167917000" ] && [ "$pf1" = "$pf" ] && grep -q "[1-9][0-9]* parallel site" "$TMP/pf.err" && pass=$((pass+1)) || { fail=$((fail+1)); echo "FAIL a loop started early: '$pf' '$pf1'"; }
# FUSION: a pipeline over a list two million long is one loop -- no list is built, and the filter's two arms,
# which step to the same next call, stay tail calls (bound first, they were a recursion two million deep).
printf '%s\n' '(sfoldl (\a (\x (add a x))) 0 (sfilter (\x (eq (mod x 2) 0)) (smap (\x (mul x x)) (srange 0 2000000))))' > "$TMP/fu.lin"
fu=$(LIN_FN_DEBUG=1 timeout 120 "$LIN_BIN" "$TMP/fu.lin" 2>"$TMP/fu.err"); fu1=$(timeout 120 "$LIN_BIN" -t 1 "$TMP/fu.lin" 2>/dev/null)
[ "$fu" = "=> 1333331333334000000" ] && [ "$fu1" = "$fu" ] && [ "$(grep -c "fused" "$TMP/fu.err")" -ge 3 ] && pass=$((pass+1)) || { fail=$((fail+1)); echo "FAIL a fused pipeline: '$fu' '$fu1'"; }
# A producer whose list ends in another list (sappend): the consumer goes on with that list.
printf '%s\n' '(define up (\i (\n (\rest (if (eq i n) rest (scons i (up (add i 1) n rest)))))))' \
  '(define sm (\s (\a (match s (snil a) ((scons h t) (sm t (add a h)))))))' \
  '(sm (up 0 1000 (scons 5000 (scons 7 snil))) 0)' > "$TMP/fa.lin"
fa=$(LIN_FN_DEBUG=1 timeout 120 "$LIN_BIN" "$TMP/fa.lin" 2>"$TMP/fa.err"); fan=$(LIN_FN_OFF=1 timeout 120 "$LIN_BIN" "$TMP/fa.lin" 2>/dev/null)
[ "$fa" = "=> 504507" ] && [ "$fan" = "$fa" ] && grep -q "fused" "$TMP/fa.err" && pass=$((pass+1)) || { fail=$((fail+1)); echo "FAIL fusion onto a list's own end: '$fa' net '$fan'"; }
# A LOOP WHOSE STEPS ARE INDEPENDENT: each step's inner loop reads only the step, so all of them run at once
# and are folded in order -- here with a fold that is not associative (a*3 + x), so order matters.
printf '%s\n' '(datatype P (pr (a num) (b num)))' \
  '(define work (\i (\n (\s (if (eq n 0) (pr s i) (work i (sub n 1) (add s (mod (mul i n) 7))))))))' \
  '(define go (\i (\n (\acc (if (eq i n) acc (go (add i 1) n (match acc ((pr a b) (match (work i 300 0) ((pr x y) (pr (add (mul a 3) x) (add b y))))))))))))' \
  '(match (go 0 12 (pr 0 0)) ((pr a b) (add (mod a 1000000007) b)))' > "$TMP/pl.lin"
pl=$(LIN_FN_DEBUG=1 timeout 120 "$LIN_BIN" "$TMP/pl.lin" 2>"$TMP/pl.err"); pl1=$(timeout 120 "$LIN_BIN" -t 1 "$TMP/pl.lin" 2>/dev/null)
pln=$(LIN_FN_OFF=1 timeout 300 "$LIN_BIN" "$TMP/pl.lin" 2>/dev/null)
[ -n "$pl" ] && [ "$pl1" = "$pl" ] && [ "$pln" = "$pl" ] && grep -q "folds independent steps" "$TMP/pl.err" && pass=$((pass+1)) || { fail=$((fail+1)); echo "FAIL independent steps folded in order: '$pl' -t 1 '$pl1' net '$pln'"; }
# A NUMERIC unit whose loop folds an inner loop's result (mandel's shape) still compiles: the parallel fold of
# independent steps is a data unit's, and a numeric unit has its own parallel reduction.
printf '%s\n' '(define it (\a (\k (if (eq k 0) a (it (mod (add (mul a a) 7) 1009) (sub k 1))))))' \
  '(define cl (\y (\x (\acc (if (eq x 0) acc (cl y (sub x 1) (add acc (it (add x y) 20))))))))' \
  '(define rw (\y (\acc (if (eq y 0) acc (rw (sub y 1) (add acc (cl y 8 0)))))))' '(rw 5 0)' > "$TMP/nm.lin"
nm=$(LIN_FN_DEBUG=1 timeout 120 "$LIN_BIN" "$TMP/nm.lin" 2>"$TMP/nm.err"); nmn=$(LIN_FN_OFF=1 timeout 300 "$LIN_BIN" "$TMP/nm.lin" 2>/dev/null)
[ -n "$nm" ] && [ "$nm" = "$nmn" ] && grep -q "folded a call" "$TMP/nm.err" && pass=$((pass+1)) || { fail=$((fail+1)); echo "FAIL a numeric nested loop: '$nm' net '$nmn'"; }
# ...but a step that reads the accumulator only through a function it specialises -- a closure capturing it,
# lifted to a parameter -- is not independent: each step needs the one before.
printf '%s\n' '(define tot (\s (\a (match s (snil a) ((scons h t) (tot t (add a h)))))))' \
  '(define go (\k (\u (if (eq k 0) u (go (sub k 1) (smap (\x (add x (tot u 0))) (srange 0 3)))))))' \
  '(let ((r (go 6 (scons 1 (scons 1 (scons 1 snil)))))) (add (tot r 0) (mul 1000 (tot r 1))))' > "$TMP/pd2.lin"
pd2=$(timeout 120 "$LIN_BIN" "$TMP/pd2.lin" 2>/dev/null); pd2n=$(LIN_FN_OFF=1 timeout 300 "$LIN_BIN" "$TMP/pd2.lin" 2>/dev/null)
[ -n "$pd2" ] && [ "$pd2" = "$pd2n" ] && pass=$((pass+1)) || { fail=$((fail+1)); echo "FAIL a step reading the accumulator through a closure: '$pd2' net '$pd2n'"; }
# ONE VALUE GIVEN TO TWO CALLS is owned by neither: each `fact` updates its accumulator in place, and the
# starting number they share must survive the first (it was freed under the second).
printf '%s\n' '(define fact (\n (\a (if (eq n 0) a (fact (sub n 1) (big_mul_small a n))))))' \
  '(let ((x (big_of 1))) (big_to_string (big_mul (fact 20 x) (fact 25 x))))' > "$TMP/sh2.lin"
sh2=$(LIN_FN_POISON=1 timeout 120 "$LIN_BIN" "$TMP/sh2.lin" 2>/dev/null)
[ "$sh2" = '=> "37737254063669622951147441236213760000000000"' ] && pass=$((pass+1)) || { fail=$((fail+1)); echo "FAIL one value given to two owning calls: '$sh2'"; }
# A TEMPORARY -- a number built only to be read by one call -- is dropped when the call returns.
printf '%s\n' '(define go (\i (\a (\n (if (eq i 0) n (go (sub i 1) a (if (gt (big_cmp (big_mul_small a 3) (big_mul_small a 2)) 0) (add n 1) n)))))))' \
  '(go 20000 (big_of 123456789123456789) 0)' > "$TMP/td.lin"
td=$(timeout 120 "$LIN_BIN" "$TMP/td.lin" 2>/dev/null); td1=$(timeout 120 "$LIN_BIN" -t 1 "$TMP/td.lin" 2>/dev/null); tdl=$(left "$TMP/td.lin")
[ "$td" = "=> 20000" ] && [ "$td1" = "$td" ] && [ -n "$tdl" ] && [ "$tdl" -le 10 ] && pass=$((pass+1)) || { fail=$((fail+1)); echo "FAIL a temporary dropped: '$td' '$td1', $tdl blocks left unfreed"; }
# A FIELD of a consumed record, lent and then dead, is dropped where its paths end -- and a LOCAL likewise.
printf '%s\n' '(datatype R (r (k num) (l Seq num)))' \
  '(define up (\n (\a (if (eq n 0) a (up (sub n 1) (scons n a))))))' \
  '(define tot (\s (\a (match s (snil a) ((scons h t) (tot t (add a h)))))))' \
  '(define mk (\i (\n (if (eq n 0) (r i (up (add (mod i 7) 3) snil)) (mk i (sub n 1))))))' \
  '(define go (\i (\acc (if (eq i 0) acc (match (mk i 2) ((r k l) (go (sub i 1) (add acc (add k (tot l 0))))))))))' \
  '(go 3000 0)' > "$TMP/fd.lin"
fd=$(timeout 120 "$LIN_BIN" "$TMP/fd.lin" 2>/dev/null); fdl=$(left "$TMP/fd.lin")
[ "$fd" = "=> 4570482" ] && [ "$fdl" = 0 ] && pass=$((pass+1)) || { fail=$((fail+1)); echo "FAIL a field dropped: '$fd', $fdl blocks left unfreed"; }
# THE SAME PROGRAMS WITH FREED BLOCKS POISONED (LIN_FN_POISON): a block read after it is freed reads an address
# nothing is at, so a drop made too early fails here rather than by luck.
for f in fd sh2 td pa bm; do
  [ -f "$TMP/$f.lin" ] || continue
  a=$(timeout 120 "$LIN_BIN" "$TMP/$f.lin" 2>/dev/null); b=$(LIN_FN_POISON=1 timeout 120 "$LIN_BIN" "$TMP/$f.lin" 2>/dev/null)
  [ -n "$a" ] && [ "$a" = "$b" ] && pass=$((pass+1)) || { fail=$((fail+1)); echo "FAIL $f with freed blocks poisoned: '$b', not '$a'"; }
done
# (a trie node consumed while one of its children is PICKED by index: the pick reads the block itself, so it is
# loaded before the node is freed)
printf '%s\n' '(aget (apush (array 1024 0) 77) 1024)' > "$TMP/ap.lin"
ap=$(LIN_FN_POISON=1 timeout 120 "$LIN_BIN" "$TMP/ap.lin" 2>/dev/null)
[ "$ap" = "=> 77" ] && pass=$((pass+1)) || { fail=$((fail+1)); echo "FAIL a picked child of a freed trie node: '$ap'"; }
pp=$(LIN_FN_POISON=1 timeout 120 "$LIN_BIN" "$TMP/pd.lin" 2>/dev/null)
[ "$pp" = "=> 127083" ] && pass=$((pass+1)) || { fail=$((fail+1)); echo "FAIL pidigits 600 with freed blocks poisoned: '$pp'"; }
# READ, THEN MOVE: a branch that reads a number from a list and then hands the list on whole moves it once (the
# number is loaded at the match), so the list stays the callee's to rebuild in place.
printf '%s\n' '(define bump (\s (match s (snil snil) ((scons h t) (scons (add h 1) (bump t))))))' \
  '(define go (\k (\s (\acc (if (eq k 0) acc (match s (snil acc) ((scons h t) (go (sub k 1) (bump s) (add acc h)))))))))' \
  '(go 2000 (srange 0 50) 0)' > "$TMP/rm.lin"
rm1=$(timeout 120 "$LIN_BIN" "$TMP/rm.lin" 2>/dev/null); rmp=$(LIN_FN_POISON=1 timeout 120 "$LIN_BIN" "$TMP/rm.lin" 2>/dev/null)
[ "$rm1" = "=> 1999000" ] && [ "$rmp" = "$rm1" ] && pass=$((pass+1)) || { fail=$((fail+1)); echo "FAIL read then move: '$rm1' poisoned '$rmp'"; }
# A unit without data has no allocator: no drop or copy function is written into it.  (In test/array.lin's net
# one was, and the unit did not compile -- the net computed it instead.)
LIN_FN_DEBUG=1 timeout 300 "$LIN_BIN" "$ROOT/test/array.lin" >/dev/null 2>"$TMP/af.err"
! grep -q "error:" "$TMP/af.err" && grep -q "folded a call" "$TMP/af.err" && pass=$((pass+1)) || { fail=$((fail+1)); echo "FAIL test/array.lin's units: a generated unit did not compile"; }
# OWNED ALL THE WAY DOWN: `keep` stores a shared list as a list's rest, so no list's rest is owned by
# constructor -- but the list `go` rebuilds at every step is built fresh and used once, so its count is one and
# `bump` rebuilds it in place: 3,000 steps over 200 cells build the 200 once, not 600,000.
printf '%s\n' '(define bump (\s (match s (snil snil) ((scons h t) (scons (add h 1) (bump t))))))' \
  '(define go (\k (\s (if (eq k 0) s (go (sub k 1) (bump s))))))' \
  '(define tot (\s (\a (match s (snil a) ((scons h t) (tot t (add a h)))))))' \
  '(define keep (\x (\s (scons x s))))' \
  '(let ((b (srange 0 3))) (add (tot (keep 7 b) 0) (add (tot b 0) (tot (go 3000 (srange 0 200)) 0))))' > "$TMP/pv.lin"
pv=$(timeout 120 "$LIN_BIN" "$TMP/pv.lin" 2>/dev/null); pvp=$(LIN_FN_POISON=1 timeout 120 "$LIN_BIN" "$TMP/pv.lin" 2>/dev/null)
pvb=$(LIN_FN_STATS=1 timeout 120 "$LIN_BIN" -t 1 "$TMP/pv.lin" 2>&1 >/dev/null | sed -n 's/^lin: blocks of [0-9]* words: \([0-9]*\) built.*/\1/p' | awk '{b+=$1} END {print b+0}')
[ "$pv" = "=> 619913" ] && [ "$pvp" = "$pv" ] && [ "$pvb" -lt 1000 ] && pass=$((pass+1)) || { fail=$((fail+1)); echo "FAIL owned all the way down: '$pv' poisoned '$pvp', $pvb blocks built"; }
# A FOREIGN CALL THE COMPILER DOES NOT KNOW is still a call: `(ccall "strlen" ..)` has the shape of a cell, and a
# unit that read it as data computed the cells' number (562346783457377, measured) where the net makes the call.
printf '%s\n' '(define f (\n (\a (if (eq n 0) a (f (sub n 1) (add a (ccall "strlen" (cons "abc" nil))))))))' '(f 4 1)' > "$TMP/fc.lin"
fc=$(timeout 120 "$LIN_BIN" "$TMP/fc.lin" 2>/dev/null); fcn=$(LIN_FN_OFF=1 timeout 120 "$LIN_BIN" "$TMP/fc.lin" 2>/dev/null)
[ "$fc" = "=> 13" ] && [ "$fcn" = "$fc" ] && pass=$((pass+1)) || { fail=$((fail+1)); echo "FAIL foreign call in a unit: compiled '$fc', net '$fcn', want '=> 13'"; }
# A BOOLEAN THROUGH A RECURSION, AND A BRANCH BETWEEN TWO LISTS: each was declined ("a closure where a number
# belongs") -- a boolean parameter read as data, and a fold of independent steps that wrote no accumulator line.
# Compiled here means compiled: the net's answer, and nothing declined.
printf '%s\n' '(define go (\k (\flag (\acc (if (is_zero k) acc (go (sub k 1) (not flag) (if flag (add acc 2) (add acc 1))))))))' \
  '(go 100 bool.true 0)' > "$TMP/bp.lin"
printf '%s\n' '(define sum (\l (match l (nil 0) ((cons h t) (add h (sum t))))))' \
  '(define a (\n (\r (cons 1 (cons n r)))))' '(define b (\n (\r (cons 2 (cons n (cons n r))))))' \
  '(define loop (\i (\s (if (is_zero i) s (loop (sub i 1) (add s (sum (if (eq (mod i 2) 0) (a i nil) (b i nil)))))))))' \
  '(loop 100 0)' > "$TMP/bl.lin"
for c in "bp 150" "bl 7700"; do
  set -- $c
  got=$(LIN_FN_REPORT=1 timeout 120 "$LIN_BIN" "$TMP/$1.lin" 2>"$TMP/$1.err")
  [ "$got" = "=> $2" ] && ! grep -q "declined" "$TMP/$1.err" && pass=$((pass+1)) || { fail=$((fail+1)); echo "FAIL $1: '$got', want '=> $2' with nothing declined: $(grep -v '^ *$' "$TMP/$1.err" | tail -3)"; }
done
# AN ARGUMENT THAT CALLS ANOTHER FUNCTION, beside an argument that IS a function: the function argument is read
# first, to specialise the callee to it, and what that read remembered named the other function by the number the
# callee then took -- `r8 g (r1 7 8)` called r8 for r1 (8 for 0), or itself without end (test/fuzz_net.py, seed 4).
printf '%s\n' '(define r1 (\n (\a (if (leq 0 0) 0 (r1 0 0)))))' '(define r8 (\f (\n (if (leq n 0) 0 (bor n (r8 f 0))))))' \
  '(let ((v14 (r1 7 8))) (r8 (\x23 v14) v14))' > "$TMP/ac.lin"
printf '%s\n' '(define r1 (\f (\n (if (eq 0 0) (f 0) (r1 f 0)))))' '(r1 (let ((v7 (r1 (\x8 0) 3))) (\x10 (div v7 v7))) 3)' > "$TMP/as.lin"
for c in ac as; do
  got=$(LIN_NO_CACHE=1 timeout 120 "$LIN_BIN" "$TMP/$c.lin" 2>&1 | head -c 200)
  [ "$got" = "=> 0" ] && pass=$((pass+1)) || { fail=$((fail+1)); echo "FAIL $c: '$got', want '=> 0'"; }
done
# A VALUE THAT NEEDS ITSELF: a function that keeps wrapping the function it is handed leaves fans the compiler's read
# goes round through for ever.  It declines and the net computes it; it ran the stack out (test/fuzz_net.py, seed 8).
printf '%s\n' '(define r5 (\n (\g (if (eq n 0) g (r5 (sub n 1) (\x6 (g x6)))))))' '(r5 5 (\x26 (r5 7 (\x27 x26) 0)) 0)' > "$TMP/wr.lin"
got=$(LIN_NO_CACHE=1 timeout 120 "$LIN_BIN" "$TMP/wr.lin" 2>&1 | head -c 200)
[ "$got" = "=> 0" ] && pass=$((pass+1)) || { fail=$((fail+1)); echo "FAIL wr: '$got', want '=> 0'"; }
# FOUND BY test/fuzz_data.py, each with a cold native cache so the unit is built:
#   an empty list handed to a list the compiler made a vector was its tag, not a vector (a segfault);
#   a cons cell rebuilt as a constructor with a tag word kept one field where the other layout had it (a wrong answer);
#   a list without end ran the stack out between the runtime's looks at it (a segfault, where the net answers);
#   a program's constructor taking a library constructor's name took over the library's patterns (an error).
printf '%s\n' '(define r1 (\f (\l (match l (nil nil) ((cons h t) (r1 f t))))))' '(define sl (\l (\a (match l (nil a) ((cons h t) (sl t 0))))))' '(sl (r1 (\x -3) nil) 0)' > "$TMP/d1.lin"
printf '%s\n' '(datatype Sh (sa (x num)) (sb (x num) (y num)) (sc))' '(define r6 (\n (cons n (r6 0))))' '(match (match (r6 12) ((cons h t) (sa h)) (nil (sa 0))) ((sa x) x) ((sb y z) 0) (sc -1))' > "$TMP/d2.lin"
printf '%s\n' '(define first (\l (match l (nil 0) ((cons h t) h))))' '(define r1 (\n (cons n (r1 (add n 1)))))' '(first (r1 5))' > "$TMP/d3.lin"
printf '%s\n' '(datatype (Tr a) (tleaf) (tnode (v a) (l Tr a) (r Tr a)))' '(aget (array 40 (match (tnode 3 tleaf tleaf) (tleaf 0) ((tnode v l r) v))) 39)' > "$TMP/d4.lin"
for c in d1:0 d2:12 d3:5 d4:3; do
  n=${c%:*}
  got=$(LIN_NO_CACHE=1 LIN_NATIVE_CACHE="$TMP/native-$n" timeout 120 "$LIN_BIN" "$TMP/$n.lin" 2>&1 | head -c 200)
  [ "$got" = "=> ${c#*:}" ] && pass=$((pass+1)) || { fail=$((fail+1)); echo "FAIL $n: '$got', want '=> ${c#*:}'"; }
done
# A FUNCTION ARGUMENT THAT IS COMPUTED -- `(pick 1)` choosing between two lambdas -- is specialised to like one
# written there.  Declined, the loop ran on the net, whose closure arithmetic is soft: 100,000 steps ran out of memory.
printf '%s\n' '(define loop (\n (\f (\a (if (eq n 0) a (loop (sub n 1) f (f a)))))))' '(define pick (\k (if (eq k 0) (\x (add x 1)) (\x (mul x 3)))))' '(loop 100000 (pick 1) 1)' > "$TMP/pick.lin"
got=$(LIN_NO_CACHE=1 timeout 120 "$LIN_BIN" "$TMP/pick.lin" 2>&1 | head -c 200)
[ "$got" = "=> -3665183052406099839" ] && pass=$((pass+1)) || { fail=$((fail+1)); echo "FAIL pick: '$got'"; }
# A LIST A CLOSURE CAPTURES is a vector like any other: `u`, read by the function mapped over the range, was left as
# cells, and every row walked it cell by cell (bench/spectralnorm.lin).  The answer, and that it is the vector now.
printf '%s\n' '(define row (\i (\j (\u (\acc (match u (snil acc) ((scons h t) (row i (add j 1) t (add acc (mul (add i j) h))))))))))' '(define av (\n (\u (smap (\i (row i 0 u 0)) (srange 0 n)))))' '(define power (\k (\n (\u (if (eq k 0) u (power (sub k 1) n (av n u)))))))' '(ssum (power 3 100 (srange 0 100)))' > "$TMP/capt.lin"
got=$(LIN_NO_CACHE=1 timeout 120 "$LIN_BIN" "$TMP/capt.lin" 2>&1 | head -c 200); net=$(LIN_FN_OFF=1 timeout 120 "$LIN_BIN" "$TMP/capt.lin" 2>&1 | head -c 200)
[ "$got" = "$net" ] && pass=$((pass+1)) || { fail=$((fail+1)); echo "FAIL capt: compiled '$got', net '$net'"; }
# A CALL READ IN WHILE ANOTHER COMPILES: reading a data argument reduced the net, a call met there compiled a unit of
# its own, and the first call's argument array -- sized from counts that unit had reset -- was written past its end.
cat > "$TMP/reent.lin" <<'LIN'
(datatype (Tr a) (tleaf) (tnode (v a) (l Tr a) (r Tr a)))
(datatype Sh (sa (x num)) (sb (x num) (y num)) (sc))
(define sumlist (\l (\a 0)))
(define sumtree (\t (match t (tleaf 1) ((tnode v a b) (sumtree a)))))
(define sumarr (\v (\i (\a 0))))
(define r1 (\n (\k (if (leq n 0) tleaf (tnode k tleaf (r1 0 k))))))
(define r8 (\n (\k tleaf)))
(sumtree (tnode 0 (r1 (band 1 7) (match sc ((sa x15) 0) ((sb y16 z17) 12) (sc 0))) (r1 (band -2 7) (match sc ((sa x22) 0) ((sb y23 z24) 0) (sc 0)))))
LIN
got=$(LIN_NO_CACHE=1 LIN_NATIVE_CACHE="$TMP/native-reent" timeout 120 "$LIN_BIN" "$TMP/reent.lin" 2>&1 | head -c 200)
[ "$got" = "=> 1" ] && pass=$((pass+1)) || { fail=$((fail+1)); echo "FAIL reent: '$got', want '=> 1'"; }
# A VECTOR LEAVING THROUGH A BRANCH: a call under a `match` kept returning a vector where cells were read, and the
# program printed a function.  (`r1` builds a list; one arm of the match is it, and the match is a cell's rest.)
printf '%s\n' '(define sl (\l (\a (match l (nil a) ((cons h t) (sl t (add (mul a 31) h)))))))' '(define r1 (\f (\l (match l (nil nil) ((cons h t) (cons (f h) (r1 f t)))))))' '(sl (cons 1 (match (r1 (\x x) (cons -3 nil)) ((cons h u) (r1 (\x 0) nil)) (nil nil))) 0)' > "$TMP/branch.lin"
got=$(LIN_NO_CACHE=1 timeout 120 "$LIN_BIN" "$TMP/branch.lin" 2>&1 | head -c 200)
[ "$got" = "=> 1" ] && pass=$((pass+1)) || { fail=$((fail+1)); echo "FAIL branch: '$got', want '=> 1'"; }
# DECLINES WITHOUT END: a recursion whose calls differ at every level was compiled for, and declined, thousands of
# times -- over 200 s, where the net alone takes 4.  One expression's declines are bounded now.
cat > "$TMP/declines.lin" <<'LIN'
(datatype T (leaf (v num)) (node (l T) (r T) (w num)))
(datatype P (pr (a num) (b num)))
(datatype L (lnil) (lcons (h num) (t L)))
(define tree1 (\k (if (lt k 2) (mod k k) (sub (tree1 (sub k 1)) (tree1 (sub k 2))))))
(define pb2 (\k (if (eq k 0) lnil (lcons (mod k 8) (pb2 (sub k 1))))))
(define cl3 (\l (match l ((lcons 4 (lcons q rest)) (sub (add q q) (cl3 rest))) ((lcons a (lcons q rest)) (add (band q a) (cl3 rest))) ((lcons a lnil) (bor a a)) (lnil 5))))
(define nm4 (\k (match k (4 (band 0 11)) (1 (bor -9 21)) (j (if (lt j 2) j (add (nm4 (sub j 1)) (nm4 (sub j 2))))))))
(define build5 (\k (if (eq k 0) snil (scons (mul (div k 7) (mul k k)) (build5 (sub k 1))))))
(define map6 (\s (match s (snil snil) ((scons h t) (scons (mod (mod 6 7) 2) (map6 t))))))
(define filter7 (\s (match s (snil snil) ((scons h t) (if (gt (add 22 5) (bxor h 3)) (scons h (filter7 t)) (filter7 t))))))
(define fold8 (\s (\a (match s (snil a) ((scons h t) (fold8 t (band (div a 7) h)))))))
(define build9 (\k (if (eq k 0) snil (scons k (build9 (sub k 1))))))
(define map10 (\s (match s (snil snil) ((scons h t) (scons (mul (mul h h) (bor h h)) (map10 t))))))
(define filter11 (\s (match s (snil snil) ((scons h t) (if (eq (bor h h) h) (scons h (filter11 t)) (filter11 t))))))
(define fold12 (\s (\a (match s (snil a) ((scons h t) (fold12 t (bor h (mul -1 -4))))))))
(sub (bxor (bxor (add (tree1 2) (cl3 (pb2 6))) (nm4 5)) (let ((l (filter7 (map6 (build5 9))))) (add (fold8 l 0) (fold8 l 1)))) (let ((l (map10 (map10 (build9 5628))))) (add (fold12 l 0) (fold12 l 1))))
LIN
got=$(LIN_NO_CACHE=1 LIN_NATIVE_CACHE="$TMP/native-declines" timeout 150 "$LIN_BIN" "$TMP/declines.lin" 2>&1 | head -c 200)
[ "$got" = "=> -31" ] && pass=$((pass+1)) || { fail=$((fail+1)); echo "FAIL declines: '$got', want '=> -31'"; }
# A FUNCTION ARGUMENT THAT CAPTURES A CALL OF THE SAME RECURSION: the compiler's trial read of the argument numbered
# the captured call's function, threw the functions away and kept the value -- which then named the outer one, and
# the unit called itself until the stack ran out (fuzz_net seed 42).
printf '%s\n' '(define r1 (\f (\n (if (eq n 0) 0 (add (f n) (r1 f 0))))))' '(r1 ((\x (\y (bxor x x))) (r1 (\z z) 6)) 5)' > "$TMP/capcall.lin"
got=$(LIN_NO_CACHE=1 timeout 120 "$LIN_BIN" "$TMP/capcall.lin" 2>&1 | head -c 200)
[ "$got" = "=> 0" ] && pass=$((pass+1)) || { fail=$((fail+1)); echo "FAIL capcall: '$got', want '=> 0'"; }
# TRIAL READS WITHOUT END: asking whether an argument is a function evaluated it, which asked again about every call
# it met, at no cost to any budget -- the work multiplied with each level (fuzz_net seed 41: nothing in minutes).
printf '%s\n' '(define r1 (\n (\g (if (eq n 0) g (r1 0 (\x2 0))))))' '(define r4 (\n (\g (if (leq n 0) g (r4 (sub n 1) (\x5 (if (gt x5 (r1 0 g 0)) 0 n)))))))' '(r4 0 (if (leq (r4 7 (\x11 x11) -2) 0) 0 (\x15 x15)) 0)' > "$TMP/trial.lin"
got=$(LIN_NO_CACHE=1 timeout 120 "$LIN_BIN" "$TMP/trial.lin" 2>&1 | head -c 200)
[ "$got" = "=> 0" ] && pass=$((pass+1)) || { fail=$((fail+1)); echo "FAIL trial: '$got', want '=> 0'"; }
# CALLS THAT EACH READ THE OTHER'S ARGUMENT: a fan the net had not opened led the compiler's read round from one call's
# argument to the other's and back, for as long as there was fuel (fuzz_net seed 100 program 180, seed 107 program 57).
printf '%s\n' '(define r1 (\n (\a ((if (eq 0 0) (\b 0) (\b (r1 0 0))) 0))))' '(define r3 (\n (\a (if (leq n 0) a (r3 (sub n 1) (div 0 (r1 0 a)))))))' '((\f27 (f27 4)) (\x28 (r3 x28 0)))' > "$TMP/round1.lin"
printf '%s\n' '(define r2 (\n (\a ((if (leq 0 0) (\b 0) (\b (r2 0 0))) 0))))' '(define r5 (\n (\a (if (eq n 0) (if (leq a 0) 0 7) (r5 (sub n 1) (band 0 (r2 6 a)))))))' '(if (geq 0 (r5 6 -3)) 0 3)' > "$TMP/round2.lin"
for p in round1 round2; do
  got=$(LIN_NO_CACHE=1 timeout 60 "$LIN_BIN" "$TMP/$p.lin" 2>&1 | head -c 200)
  [ "$got" = "=> 0" ] && pass=$((pass+1)) || { fail=$((fail+1)); echo "FAIL $p: '$got', want '=> 0'"; }
done
if [ "$fail" -eq 0 ]; then echo "fn_compile: OK ($pass checks: programs compiled from their nets equal the net's own answers, at every thread count)"; else echo "fn_compile: $fail of $((pass+fail)) failed"; fi
exit $fail
