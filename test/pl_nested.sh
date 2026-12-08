#!/usr/bin/env bash
# A loop of independent steps whose element is itself such loops compiles, and answers as the net does
# (std/drivers/fn.c, pl_emit: the modes are this loop's while it is written).
#   Binary trees: `iter` sums a check of a tree built an element, and `make` and `check` are loops of independent
#   steps too.  Writing iter's element wrote theirs, which replaced the table of how iter's element is handed its
#   inputs and freed it; iter then read the freed table and the compiler crashed (bench/binarytrees.lin printed
#   nothing).  Small enough here for the net to give the answer.
set -u
LIN_BIN="${1:-./lin}"
TMP=$(mktemp -d); trap 'rm -rf "$TMP"' EXIT
cat > "$TMP/p.lin" <<'LIN'
(datatype Tree (leaf) (node l r))
(define make (\d (if (eq d 0) (node leaf leaf) (node (make (sub d 1)) (make (sub d 1))))))
(define check (\t (match t (leaf 0) ((node l r) (add 1 (add (check l) (check r)))))))
(define iter (\i (\d (\acc (if (eq i 0) acc (iter (sub i 1) d (add acc (check (make d)))))))))
(define depths (\d (\mx (\acc (if (gt d mx) acc (depths (add d 2) mx (add acc (iter (shl 1 (add (sub mx d) 2)) d 0))))))))
(add (check (make 7)) (add (depths 2 6 0) (check (make 6))))
LIN
net=$(LIN_FN_OFF=1 timeout 120 "$LIN_BIN" "$TMP/p.lin" 2>&1)
fn=$(LIN_NO_CACHE=1 LIN_FN_DEBUG=1 timeout 120 "$LIN_BIN" "$TMP/p.lin" 2>"$TMP/err")
loops=$(grep -c "folds independent steps" "$TMP/err")
[ "$net" = "=> 1834" ] || { echo "pl_nested: FAIL the net printed '$net', not 1834"; exit 1; }
[ "$fn" = "$net" ] || { echo "pl_nested: FAIL compiled printed '$fn', the net '$net'"; exit 1; }
[ "$loops" -ge 2 ] || { echo "pl_nested: FAIL $loops loops of independent steps, not the nested two"; exit 1; }
echo "pl_nested: OK (a loop of independent steps over $((loops - 1)) more inside its element answers as the net does)"
