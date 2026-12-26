# Language reference

Lin is a pure, lazily evaluated functional language with S-expression syntax.
Functions are curried lambdas, data is declared with `datatype`, and types are
inferred.

Every example on this page is a complete program; the value after `; =>` is what
it prints.

- [Lexical structure](#lexical-structure)
- [Expressions](#expressions)
- [Definitions](#definitions)
- [Numbers](#numbers)
- [Booleans](#booleans)
- [Strings and lists](#strings-and-lists)
- [Datatypes and pattern matching](#datatypes-and-pattern-matching)
- [Types](#types)
- [Evaluation](#evaluation)
- [Modules](#modules)
- [Input and output](#input-and-output)
- [Calling C](#calling-c)
- [How values print](#how-values-print)
- [Limitations](#limitations)

## Lexical structure

A program is a sequence of parenthesised forms. A `;` starts a comment that runs
to the end of the line.

| Token | Examples |
|-------|----------|
| Integer | `42`, `-5` |
| Float | `1.5`, `-0.25` |
| String | `"hello"`, `"tab\there"` |
| Name | `x`, `str_length`, `list.head` |

A name containing a dot is qualified by a namespace: `list.head` is `head` in the
namespace `list`.

## Expressions

### Lambda and application

`(\x body)` is a function of one argument. Functions of several arguments are
nested lambdas, and application is left-associative: `(f a b)` means `((f a) b)`.

```scheme
(define compose (\f (\g (\x (f (g x))))))
((compose (\x (mul x 2)) (\x (add x 1))) 5)
; => 12
```

### Conditionals

`(if c a b)` is a core form. `c` must be a boolean, and only the chosen branch is
evaluated.

```scheme
(if (lt -1 0) 1 2)
; => 1
```

### Local bindings

`(let ((name value) ...) body)` binds names in order; a later binding may use an
earlier one.

```scheme
(let ((x 2) (y (mul x 10))) (add x y))
; => 22
```

## Definitions

`(define name expr)` binds a name for the rest of the program. A definition may
refer to itself, and definitions may refer to each other.

```scheme
(define fact (\n (if (eq n 0) 1 (mul n (fact (sub n 1))))))
(fact 20)
; => 2432902008176640000

(define is_even (\n (if (eq n 0) true (is_odd (sub n 1)))))
(define is_odd (\n (if (eq n 0) false (is_even (sub n 1)))))
(is_even 10)
; => true
```

The names `_op`, `_k`, `_c` and `_m` are reserved for the runtime's own
protocols and cannot be defined.

A program may define a name the standard library also uses (`snd`, `map`): the
program's code sees its own definition, and the library's code goes on seeing
the library's.

`(define! name type expr)` also states the definition's type, and the body is
checked against it once the file is read (so the body may name definitions that
come later). A concrete contradiction is an error:

```scheme
(define! half (num -> bool) (\x (div x 2)))
; error: 'half' does not have the type it states: type mismatch: num vs bool (at file.lin:1)
```

A type variable in the annotation stands for whatever the body has there, so
`(define! x a ...)` still says "take this as given". The standard library's
`define!`s are not checked: they are how it gives nominal types such as `bool`
and `float` to values that are, underneath, plain lambdas and numbers, and
a body written in the runtime's own protocol (names starting with `_`) is taken
as given too. Ordinary programs should prefer `define` and let the type be
inferred.

```scheme
(define! inc (num -> num) (\x (add x 1)))
(inc 41)
; => 42
```

## Numbers

Integers are 64-bit two's complement and wrap on overflow. Division and remainder
by zero are zero.

```scheme
(sub 3 8)                     ; => -5
(add 9223372036854775807 1)   ; => -9223372036854775808
(div 7 0)                     ; => 0
```

| Operation | Functions |
|-----------|-----------|
| Arithmetic | `add` `sub` `mul` `div` `mod` `pow` |
| Comparison | `eq` `lt` `leq` `gt` `geq` |
| Bitwise | `band` `bor` `bxor` `shl` `shr` |

Floats are IEEE-754 doubles with their own operations. Integer and float
operations do not mix; convert with `i2f` and `f2i`.

```scheme
(fadd 1.5 2.25)         ; => 3.75
(fsqrt 2.0)             ; => 1.41421
(f2i (fmul 2.5 4.0))    ; => 10
```

| Operation | Functions |
|-----------|-----------|
| Arithmetic | `fadd` `fsub` `fmul` `fdiv` `fneg` `fabs` `fmin` `fmax` `fpow` |
| Comparison | `feq` `flt` `fleq` `fgt` `fgeq` |
| Functions | `fsqrt` `ffloor` `ffract` `fsign` `fsin` `fcos` `ftan` `fatan2` |
| Conversion | `i2f` `f2i` |
| Constants | `pi` `e` |

Float arithmetic is strict IEEE: no fused multiply-add, the same results on every
machine.

## Booleans

`true` and `false` have type `bool`. `not`, `and`, `or` and `xor` combine them;
comparisons produce them; `if` consumes them.

## Strings and lists

`list a` is a datatype the language declares itself, as if by
`(datatype (list a) (cons (h a) (t list a)) (nil))` in the namespace `list`. Its
constructors are `cons` and `nil` (also `list.cons` and `list.nil`), and a list
is taken apart with `match` like any other datatype, or with `head`, `tail` and
`is_empty`. A string literal is a list of character codes, so it is a value of
the same type and needs no library.

```scheme
(cons 1 (cons 2 (cons 3 nil)))    ; => [1 2 3]
(match (cons 1 (cons 2 nil)) ((cons a (cons b _)) (add a b)) (_ 0))   ; => 3
(str_concat "foo" "bar")          ; => "foobar"
(str_length "hello")              ; => 5
(str_words "the quick brown fox")
; => (scons "the" (scons "quick" (scons "brown" (scons "fox" snil))))
```

The empty list has no head: `head nil` answers `nil` itself, which a typed
program never reads. Its tail is `nil`.

String lengths and indices count bytes, so a non-ASCII character counts as more
than one.

## Datatypes and pattern matching

`datatype` declares a type by its constructors. A constructor with no fields is a
value; a constructor with fields is a function of them.

```scheme
(datatype Shape (circle (r num)) (rect (w num) (h num)) (unit))

(define area (\s (match s
  ((circle r) (mul 3 (mul r r)))
  ((rect w h) (mul w h))
  (unit 0))))

(area (rect 3 4))
; => 12
```

A field is written `(name type)`, or just `name` to leave its type to inference.
A datatype may take type parameters and may refer to itself:

```scheme
(datatype (Tree a) (leaf) (node (v a) (l Tree a) (r Tree a)))

(define size (\t (match t
  (leaf 0)
  ((node v l r) (add 1 (add (size l) (size r)))))))

(size (node 1 (node 2 leaf leaf) leaf))
; => 2
```

`(match value branch ...)` chooses a branch by constructor. A branch is
`(pattern body)`, and a pattern is

| Pattern | Matches |
|---------|---------|
| `constructor` | a constructor without fields |
| `(constructor p ...)` | that constructor, with each field matching its pattern `p` |
| `name` | anything, binding it to `name` |
| `_` | anything |
| `5`, `-1` | that number |

so patterns nest: `((cons a (cons b rest)) ...)` takes a list of at least two
elements. Branches are tried from the top, and the first that matches is taken.
They may name constructors in any order.

```scheme
(datatype L (nil) (cons (h num) (t L)))
(define pairs (\l (match l
  ((cons a (cons b rest)) (cons (add a b) (pairs rest)))
  ((cons a nil) (cons a nil))
  (nil nil))))

(define fib (\n (match n (0 0) (1 1) (k (add (fib (sub k 1)) (fib (sub k 2)))))))
(fib 20)
; => 6765
```

A match is checked when it is read. Every value must be covered: a constructor
(or, below a constructor, a field's constructor) that no branch matches is an
error, and so is a number pattern with no branch for the other numbers. A branch
that can never be chosen, because earlier branches take every value it would, is
an error too -- which is also what catches a misspelt constructor, since an
unknown name in a pattern is a variable:

```scheme
(match c (red 1) (gren 2) (blue 3))
; error: parse error: match: the branch blue is never chosen: 'gren' is not a
;        constructor, so it is a variable and takes every value (at file.lin:1)
```

A branch may have a **guard**: `(pattern when condition body)`. The branch is
taken only if the pattern matches and the condition is true. Otherwise matching
continues with the branches below it. The guard sees the pattern's variables.
Since a guard can refuse, a match whose last branch is guarded is not exhaustive,
and the error names what the guard may refuse.

```scheme
(define sign (\n (match n (k when (lt k 0) -1) (0 0) (_ 1))))
(sign -5)
; => -1
(define firstneg (\l (match l
  ((cons h t) when (lt h 0) h)
  ((cons h t) (firstneg t))
  (nil 0))))
```

### Named fields

A field declared with a name can be read, replaced and given by that name:

| Form | Meaning |
|------|---------|
| `(get e x)` | the field `x` of `e` |
| `(with e (x v) ...)` | `e` with those fields replaced (a new value; `e` is unchanged) |
| `(new C (x v) ...)` | the constructor `C` applied to its fields by name, in any order |

```scheme
(datatype Point (pt (x num) (y num)))
(define p (new pt (y 2) (x 1)))
(get p x)
; => 1
(with p (x 10))
; => (pt 10 2)
```

A field name is resolved to the datatype declared last that has a field of that
name. `get` and `with` match over every constructor of that datatype, so each
constructor must have the field; a datatype whose constructors all share a `tag`
field can read `(get s tag)` from any of them. A missing, unknown or repeated
field is an error when the program is read. The forms are rewritten into `match`
and the constructor, so they cost what the hand-written match costs. Each form
applies only when its shape fits: `(get a b)` where `b` is not a field name is
still an application of a function named `get`.

A match compiles to the datatype's own dispatch (a value applied to one branch
per constructor), with a number pattern becoming an `eq` test, so nested
patterns cost what the hand-written nested matches would.

## Types

Types are inferred by Hindley–Milner unification, and every top-level form is
checked before it runs.

```scheme
(add 1 true)
; error: type mismatch: num vs bool in (add 1 true) (at file.lin:1:1)
```

An error names the two types that clash, the expression whose typing found the
clash, and where that expression is: its file, line and column, and for a
definition, the definition's name. An unbound name is reported at the name
itself, and a parse error at the character where reading stopped.

| Type | Written |
|------|---------|
| Integer | `num` |
| Boolean | `bool` |
| Float | `float` |
| Function | `a -> b` |
| List | `list a` |
| Datatype | `Tree a`, `Maybe num`, ... |

Datatypes are nominal: two types with the same shape but different names are
different types. `:type` in the REPL prints the type of any expression.

## Evaluation

Lin is lazy: a value is computed when something needs it, and at most once however
many places use it. A program can therefore define more than it consumes.

```scheme
(shead 0 (smap (\x (add x 1)) (srange 0 1000000000000)))
; => 1
```

There is no mutation. Updating a structure produces a new one; when nothing else
holds the old one, compiled code performs the update in place, so persistence
costs nothing where it is not used.

Independent subcomputations may run on different threads. Because programs are
pure, the result never depends on the number of threads.

## Modules

A source file can place its definitions in a namespace, and other code can refer
to them by qualified name or open the namespace.

```scheme
(namespace geom)
(define area (\w (\h (mul w h))))
(namespace _)                ; back to the top level

(geom.area 3 4)              ; => 12

(export geom)                ; make the names available unqualified
(area 5 6)                   ; => 30
```

| Form | Meaning |
|------|---------|
| `(namespace n)` | Definitions that follow are named `n.name`; `(namespace _)` returns to the top level |
| `(export n)` | Make the names of `n` available unqualified. Names beginning with `_` are private and are not exported |
| `(open n)` | As `export`, for a namespace defined elsewhere |
| `(load "file.lin")` | Read another source file. A `std/` path names a library module |

The standard library needs no `load`. Each module is read the first time a
program uses one of its names, and it means what it would have meant read
before the program: a name the program defines itself (a constructor `scons`
of its own datatype, say) keeps the program's meaning, even where the library
has the same name in a namespace it opens.

## Input and output

A top-level expression's value is printed. Programs that interact with the world
describe their effects as a chain of continuations, built with `std/io.lin`:

```scheme
(io_print "What is your name? "
  (io_read (\name
    (io_print (str_concat "Hello, " name) io_done))))
```

| Function | Meaning |
|----------|---------|
| `(io_print s k)` | Write the string `s`, then continue with `k` |
| `(io_read k)` | Read a line from standard input and pass it to `k` |
| `(io_read_all k)` | Read all of standard input and pass it to `k` |
| `(io_file path k)` | Read the file at `path` and pass its contents to `k` |
| `(io_write_to dst s k)` | Write `s` to standard output (`dst` 1) or standard error (`dst` 2), then continue with `k` |
| `(io_wait source k)` | Wait for a result from a file descriptor, a command (`"!cmd"`), a file (`"file:path"`) or a timer (`"sleep:ms"`) |
| `io_done` | Finish |

## Calling C

`(ccall "name" args)` calls a C function by name with a list of arguments.
`load_lib` opens a shared library first if the function is not already loaded.

```scheme
(ccall "atoi" (cons "42" nil))
; => 42
```

See [`std/ffi.lin`](../std/ffi.lin) and
[`examples/systems-ffi/`](../examples/systems-ffi).

## How values print

A result is printed according to its type:

| Value | Printed as |
|-------|------------|
| Integer, float | `42`, `3.75` |
| Boolean | `true`, `false` |
| String | `"hello"` |
| List | `[1 2 3]`, `["a" "b"]` |
| Datatype value | Its constructors by name: `(node 1 leaf leaf)` |
| Function | A lambda term: `(\a a)` |

## Limitations

- Patterns have no string or float literals.
- A type variable in a `define!` annotation is not held to be polymorphic: the
  body only has to agree with the annotation, not be as general as it.
- There are no type classes or traits: integer and float operations have
  different names, and a container's element operations are passed explicitly
  (see `omap_insert`).
- Fields are named only within a datatype: two datatypes with a field of the
  same name resolve it to the later one.
