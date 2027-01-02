#!/usr/bin/env python3
"""No hardcoded limits.

Lin's rule is that a limit is DERIVED from the data (a net's node count, a spine's length, a graph's
class count) rather than chosen -- and that a chosen one, where it survives, is written down with a
reason instead of hiding in the tree.  This test is that writing-down: it audits the core and the
drivers for fixed-size scratch and numeric guards, and fails on anything that is neither structural
nor declared below.

It cannot know *semantically* whether an array is a cap (a node has 3 ports -- structure, not a limit),
so the classification is explicit.  What it guarantees is the property that matters: a new hardcoded
limit cannot land quietly.

Print `--list` for the whole inventory.
"""
import re, sys, glob, os

REPO = os.path.dirname(os.path.dirname(os.path.abspath(__file__)))

# A fixed-size scratch array: `TYPE name[N]`, N a literal.  Under 16 it is the shape of the thing
# (a node's ports, a pair's ends, a format header), so it is structural by construction.
ARRAY = re.compile(r"\b(?:int|long|char|unsigned|size_t|double|Val|Port|void\s*\*)\s+\**(\w+)\s*\[\s*(\d+)\s*\]")
# A numeric guard: a two-digit-or-more literal compared against.  `ch < 256` is a byte, not a cap, but
# it is still a fact about the program worth stating.
GUARD = re.compile(r"(?:if|while|return|\?)[^;\n]*?(?<!<)([<>]=?\s*\d{2,})\b")
# A stated size: `#define X 256`.  The audit reads uses, so without this the definition itself is
# invisible -- and `[NAME]` downstream then looks like structure when it is that number, once removed.
DEFINE = re.compile(r"^\s*#define\s+(\w+)\s+(\d+)\b")
# An array whose size is a NAME rather than a literal: the same limit, one indirection further out.
SYMSIZE = re.compile(r"\b(?:int|long|char|unsigned|size_t|double|Val|Port|void\s*\*)\s+\**(\w+)\s*\[\s*([A-Z][A-Z0-9_]{2,})\s*\]")
# A shift, which is how a large round number gets written without digits: `1L << 24`.  Two-digit
# shift amounts only; `1 << 3` is a bit layout, not a budget.
SHIFT = re.compile(r"(?<![<\w])(\d+)[LU]*\s*<<\s*(\d{2,})\b")

# (file, finding) -> why it is allowed to be what it is.  Exact first, then the pattern table, so
# moving code does not churn this and one reason can cover a family.
DECLARED = {
    ("std/linden/linden.c", "<= 16384"): "LINDEN_RES: a requested frame size past 16384 pixels a side is ignored (the default size is kept), a typing mistake rather than a frame",
    ("std/linden/linden.c", ">= 128"): "the built-in font covers ASCII: a character outside it is drawn as nothing",
    ("std/linden/linden.c", "buf[32]"): "a 64-bit integer's decimal digits (at most 20, and a sign)",
    ("std/linden/linden.c", "< 256"): "DEFLATE (RFC 1951): literal symbols are 0-255; also the fixed Huffman table's code-length ranges",
    ("std/linden/linden.c", ">= 29"): "DEFLATE: 29 length codes",
    ("std/linden/linden.c", ">= 30"): "DEFLATE: 30 distance codes",
    ("std/linden/linden.c", "l[288]"): "DEFLATE: the fixed literal/length alphabet has 288 symbols",
    ("std/linden/linden.c", "< 280"): "DEFLATE: the fixed Huffman table's code-length ranges",
    ("std/linden/linden.c", "ord[19]"): "DEFLATE: the 19 code-length codes, in the order the format stores them",
    ("std/linden/linden.c", "cl[19]"): "DEFLATE: the 19 code-length codes",
    ("std/linden/linden.c", "< 16"): "DEFLATE: code lengths 0-15; 16-18 are repeat codes",
    ("std/linden/linden.c", ">= 13"): "PNG: the IHDR chunk is 13 bytes",
    ("std/linden/linden.c", "#define RATE 22050"): "the sound's sample rate: a format constant, not a limit on any data",
    ("std/linden/linden.c", ">= 16"): "frame command numbers: 16 and up are the 3D view's (linden3d.c), a numbering, not a limit",
    ("std/linden/linden.c", "b[256]"): "LINDEN_STATS: one line of per-stage timings (snprintf: a longer line is cut, nothing else)",
    ("std/linden/collide.c", "line[1024]"): "an .obj line: v and f lines are short; a longer one is read in pieces, and a piece that is not a v or f line is skipped",
    ("std/linden/collide.c", "ix[64]"): "an .obj face's corners: a face of more than 64 is fanned from its first 64 (an artist's collision mesh has triangles and quads)",
    ("std/linden/collide.c", "< 64"): "an .obj face's corners (the array above)",
    ("std/linden/splatpack.c", "ix[64]"): "the .ply properties the converter looks for: 14 named and 45 of the view-dependent colour, the 3DGS format",
    ("std/linden/splatpack.c", "line[512]"): "a .ply header line: the format's lines are a few words",
    ("std/linden/splatpack.c", "nm[64]"): "a .ply element or property name (the header line above)",
    ("std/linden/splatpack.c", "ty[32]"): "a .ply property type (float, uchar ...)",
    ("std/linden/splatpack.c", "< 45"): "the 3DGS format's view-dependent colour: 45 coefficients (degree 3)",
    ("std/linden/splatpack.c", "> 100"): "10 m around the scene's middle: where its up and middle are worked out from (the dense core of a capture)",
    ("std/linden/splatpack.c", "#define CHUNK 4096"): "splats a chunk: the unit the renderer culls by the view, a choice of size, not a limit on the scene",
    ("std/linden/splatpack.c", "#define EH 32"): "the far-scene environment map's rows (a probe's view past the voxel grid): its resolution",
    ("std/linden/splatpack.c", "#define EW 64"): "the environment map's columns",
    ("std/linden/splatpack.c", "#define PRAYS 256"): "rays a probe: the bake's sample count (its noise), a quality setting",
    ("std/linden/splatpack.c", "line[1024]"): "an .obj line (as collide.c's reader)",
    ("std/linden/splatpack.c", "< 64"): "an .obj face's corners (as collide.c's reader)",
    ("std/linden/splatpack.c", "> 500000"): "the probe grid's size: past half a million probes the spacing widens (a bake that stays minutes, not hours)",
    ("std/linden/splatpack.c", "> 64"): "the converter's threads: more gains nothing on a bake of this size",
    ("std/linden/splatpack_load.h", "#define UNTONE_N 1024"): "the inverse tone curve's table: its resolution, interpolated",
    ("std/linden/splatpack_load.h", "> 65535"): "a cloud id, as linden3d.c's ids: a number a game chooses",
    ("std/linden/splatpack_load.h", "> 4000000"): "probes in a pack: a corrupt count is refused before it is allocated (the converter makes at most half a million)",
    ("std/drivers/fn.c", "#define FF_NODES 200"): "a counted float fold writes its step out as a tree: a bigger step keeps the loop it had, same answer",
    ("std/linden/linden3d.c", "#define RBITS 11"): "a radix sort's digit width: three passes over a depth's 31 bits, buckets that fit a cache",
    ("std/linden/linden3d.c", "< 63"): "the radix sort's passes: the key's bits 32..62, a positive float's (its sign bit is never set)",
    ("std/linden/linden3d.c", "#define M_PI 3"): "pi, for hosts whose math.h leaves it out",
    ("std/linden/linden3d.c", "> 64"): "the renderer's threads: more than 64 bands of work in flight gains nothing on a 2D frame of this size",
    ("std/linden/linden3d.c", "> 65535"): "mesh, material and texture ids are numbers a game chooses: past 65535 is a mistake, refused (the command is ignored), and the tables stay small",
    ("std/linden/linden3d.c", "< 11"): "the material command's argument count (its format)",
    ("std/linden/linden3d.c", "#define STILE 16"): "the splats' tile, a block of pixels one thread blends: its size is a trade of work per tile against list length, not a limit on anything",
    ("std/linden/linden3d.c", "#define SCHUNK 2048"): "the splats per job when they are lit and projected: a grain of work, not a limit (a cloud of any size is so many jobs)",
    ("std/linden/linden3d.c", "cnt[257]"): "a radix sort's counts: one a byte value, and one more for the prefix sum -- the radix, not a limit",
    ("std/linden/linden3d.c", "< 16"): "a texture's mipmap levels: 16 levels is a 32768-pixel texture, past the 8192 a texture may be",
    ("std/linden/linden3d.c", "< 25"): "the light-field command's argument count (its format)",
    ("std/linden/linden3d.c", "<= 4000000"): "the light field's probes: a grid past four million probes (hundreds of MB, minutes to bake) is refused, the scene drawn without it",
    ("std/linden/linden3d.c", ">= 16"): "frame command numbers: 16 and up are the 3D view's, a numbering, not a limit",
    ("std/linden/linden3d.c", "#define BAND 16"): "rows a raster band holds: the unit of work a thread takes (a tuning, not a limit)",
    ("std/linden/linden3d.c", "#define TONE_N 4096"): "the tone-mapping table's entries (a lookup's resolution)",
    ("std/linden/linden3d.c", "#define TONE_MAX 16"): "the brightest HDR value the tone map distinguishes; brighter is white",
    ("std/linden/linden3d.c", ">= 256"): "LINDEN_SHADOW: a shadow map is 256 to 8192 texels a side; another value keeps the default",
    ("std/linden/linden3d_gl.c", ">= 1024"): "the GPU's splat shader reads the CPU's untone table, UNTONE_N (1024) entries: its end, not a limit",
    ("std/linden/linden3d_gl.c", ">= 4096"): "the GPU's tone shader reads the CPU's tone table, TONE_N (4096) entries: its end, not a limit",
    ("std/linden/linden3d_gl.c", "#define GPU_SUN_R 4096"): "the depth range the GPU's sun map encodes (0.5 - d / 2R): metres along the sun past anything a scene holds; a float depth keeps it to a fraction of a millimetre",
    ("std/linden/linden3d_gl.c", ">= 256"): "LINDEN_SHADOW, as the CPU renderer reads it: a shadow map is 256 to 8192 texels a side",
    ("std/linden/linden3d.c", "< 179"): "a camera's field of view must be between 1 and 179 degrees; another keeps 60",
    ("std/drivers/fn.c", ">= 64"): "the fork pool's spin before an idle worker yields its core (a pause, not a limit on any data)",
    ("std/drivers/fn.c", "> 20000"): "how deep the free-variable walk of a shared value goes (fv_of, WHAT A SHARED VALUE READS): deeper, the value is keyed by its whole environment as before -- less sharing, never a refusal; it bounds the walk's C stack",
    ("std/drivers/fn.c", "<< 22"): "the free-variable walks a run may take before it pays for them by evaluating (FV_FLOOR, WHAT A SHARED VALUE READS): past it a set is unknown and its value keyed by the whole environment as before -- less sharing, never a refusal; it bounds the walk where one compile is redone thousands of times",
    ("std/drivers/fn.c", "#define CALL_NEST 512"): "how deep the compiler reads calls inside one another's arguments before it takes the read to be going round a cycle (A READ THAT GOES ROUND; 51 at most over the suite): deeper, the unit declines and the net computes the same answer",
    ("std/drivers/fn.c", "name[64]"): "an FFI name read to match against the float rows: a longer name is no row (the read declines)",
    ("std/drivers/fn.c", "lit[64]"): "a float literal's text: a longer one makes the compiler decline, and the net computes it",
    ("std/drivers/fn.c", "> 4096"): "a parallel element loop's claim size, at most: a claim is about a sixteenth of a thread's share, and 4096 elements keep the last claims short enough to balance uneven elements (a claim's cost, not a size the data must fit)",
    ("std/drivers/fn.c", ">= 4096"): "a parallel reduction's threshold: below a few thousand iterations a thread costs more than it saves (measured: a 4096-step loop is ~10 us)",
    ("std/drivers/fn.c", "params[sizeof(unsigned) * 8]"): "a compiled function's parameters: one bit each of the strictness set",
    ("std/drivers/fn.c", ">= 9223372036854775808"): "2^63 in the GPU kernels' copy of i64.h's floor (THE GPU): the same definition, in GLSL",
    ("std/drivers/fn.c", "> 255"): "a byte: a compiled wait's call name is read as a string of bytes, and a word outside one is no name (the runner makes that call)",
    ("std/drivers/gpu.c", "vk_name[VK_MAX_PHYSICAL_DEVICE_NAME_SIZE]"): "the device's name, at Vulkan's own size for it (a diagnostic)",
    ("std/drivers/fn.c", "kts[64]"): "one C statement naming an int (\" lin_kt = a + %d;\"): bounded by the format",
    ("std/drivers/fn.c", "< 12"): "an element written in place runs on threads only when it is at least a dozen operations: less costs more to hand out than to compute -- a policy, never a refusal",
    ("std/runtime/i64.h", ">= 9223372036854775808"): "2^63, the range of a 64-bit integer: a floor outside it is defined as INT64_MIN (what the soft float and x86 give)",
    ("std/drivers/fn.c", "#define SHAPE_DEPTH 6"): "how deeply a shape's datatype parameters nest (a list of lists of ...) before the analysis forgets them: a function that wraps its argument once per call would otherwise grow a shape for ever -- forgetting is the old per-constructor analysis, never a wrong answer",
    ("std/drivers/fn.c", "#define Y_COPY_MAX 2048"): "how large a recursive definition may be and still be copied whole per call: a copy takes every branch, the Y knot copies only what a call reaches, so past it the knot runs the call -- a policy, never a refusal",
    ("std/drivers/fn.c", "#define SMALL_CONST_NODES 65536"): "how large a value already in the net may be and still be compiled into a unit as a constant (so the program cache can answer for it): past it the value is read in at call time instead -- a policy, never a refusal",
    ("std/drivers/fn.c", "<< 18"): "a data unit's arena: chunks of 2 MB and up are asked for in huge pages (the page's size in words, not a limit)",
    ("std/drivers/fn.c", "<< 21"): "the huge page's size (2 MB): an alignment, not a limit",
    ("std/drivers/fn.c", "> 65536"): "a data unit's arena chunk (512 KB): how much it allocates at a time, not a limit (a larger object gets its own chunk)",
    ("std/drivers/fn.c", "<< 28"): "a data unit's memory guard (2 GB of objects): past it the call is handed back to the lazy net, never a wrong answer",
    ("std/drivers/fn.c", "<< 24"): "a data unit's stack guard margin (16 MB below its 1 GB stack): past it the call is handed back to the lazy net",
    ("std/drivers/fn.c", "<< 30"): "a data unit's own stack (1 GB, reserved lazily): what the recursion guard is sized for",
    ("std/drivers/fn.c", "> 29"): "a hash finaliser's mixing shift (folds high bits of a 64-bit hash into the table index): not a limit",
    ("std/drivers/fn.c", "mm_cap[MM_N]"): "one memo table per DAG walk the compiler has (the enum counts them): not a limit on the program",
    ("std/drivers/fn.c", "mm_gen[MM_N]"): "one memo table per DAG walk the compiler has (the enum counts them): not a limit on the program",
    ("std/drivers/fn.c", "<< 20"): "a compiled function's helper-thread stack (256 MB, reserved lazily): deep recursion runs in it",
    ("src/main.c", "< 30"): "rlimit request: the core asks for a 1 GB stack, capped at what the OS allows",
    ("src/net.c", "< 30"): "table growth guard: refuses to double past 1 << 30 entries (allocation)",
    ("src/net.c", ">= 16"): "driver cap list: driven by n->ndrv, bounded by the claim region",
    ("src/net.c", "< 16"): "the claim region: its slots are a fixed ABI array, and the count is n->ndrv",
    ("src/net.c", ">= 64"): "domain ids are a closed vocabulary (LIN_ENC_*), 64 leaves room",
    ("src/net.c", "slices[16]"): "claim-region scratch: one per claim slot",
    ("src/net.c", "scaps[16]"): "claim-region scratch: one per claim slot",
    ("src/net.c", "scnts[16]"): "claim-region scratch: one per claim slot",
    ("src/net.c", "have[16]"): "claim-region scratch: one per claim slot",
    ("src/type.c", "wb[400]"): "an error's file:line:column text: a longer path is cut short in the message (display only)",
    ("src/main.c", "wb[400]"): "the same error location text, for a definition's stated type (display only)",
    ("src/type.c", "mid[256]"): "the same Scheme ABI array as f[256]",
    ("src/type.c", "dyn[256]"): "the same Scheme ABI array, for dynamic type variables",
    ("src/io.c", "< 256"): "byte range check: characters are bytes, not a program limit",
    ("src/io.c", "bits[LIN_INT_BITS]"): "a numeral's bits: the integer width IS the language's (sizeof(long) * 8)",
    ("src/lin.h", "sv[4096]"): "the Val ABI's string field: a driver-visible fixed buffer (known ABI limit)",
    ("src/type.c", "f[256]"): "free-variable set: bounded by the Scheme ABI array it is copied into",
    ("src/type.c", "f[64]"): "the same set, for a single type",
    ("src/type.c", "< 256"): "the same set, as a bound (known limit, see --list)",
    ("src/type.c", "< 26"): "renders a type variable a..z, then falls back to tN (display only)",
    ("src/type.c", "> 90"): "a type error quotes the expression it found the clash in, shortened past 90 characters (display only)",
    ("std/drivers/readback.c", "< 255"): "byte range check on a terminal payload",
    ("std/drivers/readback.c", "> 255"): "the same byte range check, from the other side",
    ("std/drivers/readback.c", "< 26"): "renders a type variable as a letter, display only",
    ("std/drivers/native.c", "> 16"): "observation-cone depth for the native claim: a driver heuristic",
    ("std/drivers/gpu.c", "0x3fffffff"): "wire bit layout: node index in the low 30 bits",
    ("std/drivers/native.c", "expr[2048]"): "expression buffer for driver diagnostics",
    ("std/drivers/readback.c", "src[1024]"): "source slice for a readback diagnostic",
    ("src/lin.h", "#define LIN_MAX_CLAIM_PAIRS 32"): "the claim storage's OWN size: every bound in the core is N_OF(that array), so the region and its guard cannot drift apart, and lin_claim_check refuses a larger claim out loud",
    ("src/lin.h", "#define LIN_MAX_CLAIM_EXITS 16"): "the claim storage's own size, as above",
    ("src/lin.h", "#define LIN_CLAIM_NODES 128"): "the claim storage's own size, as above",
    ("src/lin.h", "#define LIN_DRV_SLOTS 8"): "driver state slots in the Net ABI; the core's own table derives from this array (N_OF(((Net *)0)->drv))",
    ("src/lin.h", "exits[LIN_MAX_CLAIM_EXITS]"): "the storage that LIN_MAX_CLAIM_EXITS sizes -- bounds derive from it, never from the macro",
    ("src/lin.h", "nodes[LIN_CLAIM_NODES]"): "the storage that LIN_CLAIM_NODES sizes -- bounds derive from it, never from the macro",
    ("src/main.c", "<< 24"): "how far past the stack's limit a faulting address still counts as the stack running out (a frame's jump), for the message only",
    ("std/drivers/fn.c", "> 64"): "how deep two layouts are compared: a datatype's own arguments repeat, and past this they are taken as agreeing",
    ("src/main.c", "<< 20"): "where a form's expansion starts sharing large definitions by name: a choice of representation, nothing is refused",
    ("std/drivers/fn.c", "at[512]"): "the text `file:line` in a warning: snprintf cuts it short",
    ("std/drivers/fn.c", "#define FN_INLINE_MB 256"): "where compiling inline gives way to shared helpers: the unit is compiled again with the whole budget, nothing is refused",
    ("std/linden/linden.c", "> 24"): "half of a pixel's alpha byte: what `sprite` counts as solid",
    ("std/linden/linden.c", "<< 24"): "a sprite's place or size far past any screen, refused before it is turned into screen coordinates",
    ("std/drivers/fn.c", "#define HELPER_NODES 400"): "a closed function this large, met twice, is compiled once and called; smaller ones stay inline (a choice about code size, not a limit)",
    ("src/main.c", "#define SHARE_NODES 20000"): "a definition expanding to this many term nodes is bound once per form and shared; smaller ones are copied (a choice about sharing, not a limit)",
    ("src/main.c", "#define PATH_MAX 4096"): "POSIX path length, restated for hosts without limits.h",
    ("src/main.c", "<< 30"): "rlimit request: a 1 GB stack, capped at whatever the OS allows",
    ("src/io.c", "> 20000"): "net_reify_data's recursion depth: the C stack it walks on; deeper data is left as it is, not rebuilt",
    ("src/main.c", "<< 23"): "a constant's evaluation budget (def_precompile): past it the definition stays an expression, expanded as before -- a bound on work done ahead of demand, not on the program",
    ("src/main.c", "<< 22"): "AOT_STEP_LIMIT: the artifact build's own ceiling (known limit, next to remove)",
    ("src/net.c", "<< 30"): "table growth guard: refuses to double past 1 << 30 entries (allocation)",
    ("src/net.c", "<< 22"): "per-wave reduce quantum: work done before returning to the wave loop (scheduling, not a ceiling)",
    ("std/drivers/arith.c", "<< 22"): "the same per-wave reduce quantum, from the driver's own reducer",
    ("std/drivers/native.c", "#define FN_CACHE 256"): "driver-local symbol cache size (known limit)",
    ("std/drivers/simd.c", "#define SIMD_WIDTH 8"): "the machine's vector width, as this driver's own constant",
    ("std/runtime/pattern.h", "#define LIN_PAT_SLOTS 8"): "pattern matcher capacity per match (known limit)",
    ("std/runtime/pattern.h", "#define LIN_PAT_BINDS 8"): "pattern matcher capacity, as above",
    ("std/runtime/pattern.h", "#define LIN_PAT_CYCLES 4"): "pattern matcher capacity, as above",
    ("std/runtime/pattern.h", "#define LIN_PAT_NODES 64"): "pattern matcher capacity, as above",
    ("std/runtime/pattern.h", "#define LIN_PAT_DEPTH 48"): "pattern RECURSION DEPTH: a depth bound in the matcher (known limit, see --list)",
}
# A family reason: matched against (file, finding) in order.
PATTERNS = [
    (r"\.c$", r"^(fn|sfx)\[\d+\]$", "symbol name buffer: a longer FFI name is truncated before dlsym"),
    (r"\.c$", r"^sym\[\d+\]$", "symbol name buffer, as above"),
    (r"\.(c|h)$", r"^(path|tmp|dir|full|so|c|self_path|out|pp|p)\[\d+\]$", "path buffer: a longer path is mishandled (known limit)"),
    (r"\.c$", r"^skip\[\d+\]$", "artifact-format skip buffer while scanning back from a wire (known limit)"),
    (r"\.(c|h)$", r"^\w*\[PATH_MAX\]$", "path buffer at the OS's own limit, not one of ours"),
    (r"\.(c|h)$", r"^<< 1[046]$", "initial net capacity: grows on demand, so not a ceiling"),
    (r"main\.c$", r"^\w+\[SP_(ARGS|SLOTS)\]$", "shrinking's batched beta: one 64-bit mask of parameters; a longer list takes the one-at-a-time path, so not a ceiling"),
    (r"\.(c|h)$", r"^slots\[LIN_PAT_SLOTS\]$", "pattern matcher: its per-match slot array, at the matcher's own capacity"),
    (r"\.(c|h)$", r"^\w+\[EFF_N\]$", "enum-sized table: exactly one entry per kind, so structure, not a limit"),
    (r"pattern\.h$", r"^\w+\[LIN_PAT_\w+\]$", "pattern matcher: a per-match array at the matcher's own capacity"),
    (r"\.(c|h)$", r"^#define \w+ [0-2]$", "an enumeration tag (0..2), not a capacity: these are kinds, not sizes"),
    (r"\.c$", r"^in_buf\[\d+\]$", "stdin buffer for a driver readback: grows with the read, not a program limit"),
    (r"\.c$", r"^chunk\[BUFSIZ\]$", "one read's chunk, at stdio's own buffer size: the input buffer it fills grows"),
    (r"\.c$", r"^tmp\[\d+\]$", "scratch for a formatted diagnostic message"),
    (r"\.c$", r"^q\[\d+\]$", "quantified-variable set: the same Scheme ABI array"),
    (r"\.(c|h)$", r"^(why|msg|[A-Z]+MSG|err)\[\d+\]$", "diagnostic message buffer: truncates a message, never a value"),
    (r"\.c$", r"^dec\[\d+\]$", "lexer decode buffer for an escaped literal (known limit)"),
]

def in_comment(states, line):
    """Toggle a /* */ state, so prose about limits is not read as a limit."""
    i, n = 0, len(line)
    while i < n:
        if states["block"]:
            j = line.find("*/", i)
            if j < 0: return True
            states["block"] = False; i = j + 2
        else:
            j = line.find("/*", i)
            k = line.find("//", i)
            if k >= 0 and (j < 0 or k < j): return False      # code before any comment
            if j < 0: return False
            states["block"] = True; i = j + 2
    return states["block"]

def findings():
    out = []
    paths = sorted(glob.glob(f"{REPO}/src/*.c") + glob.glob(f"{REPO}/src/*.h") +
                   glob.glob(f"{REPO}/std/**/*.c", recursive=True) + glob.glob(f"{REPO}/std/**/*.h", recursive=True))
    for f in paths:
        rel = os.path.relpath(f, REPO)
        states = {"block": False}
        for i, line in enumerate(open(f), 1):
            if in_comment(states, line):
                continue
            code = line.split("//")[0]
            for m in ARRAY.finditer(code):
                if int(m.group(2)) >= 16:
                    out.append((rel, i, f"{m.group(1)}[{m.group(2)}]", code.strip()[:96]))
            for m in GUARD.finditer(code):
                if "<<" in code[:m.start(1)]:
                    continue                                       # a shift amount, not a guard
                out.append((rel, i, m.group(1).strip(), code.strip()[:96]))
            for m in DEFINE.finditer(line):
                out.append((rel, i, f"#define {m.group(1)} {m.group(2)}", line.strip()[:96]))
            for m in SYMSIZE.finditer(code):
                out.append((rel, i, f"{m.group(1)}[{m.group(2)}]", code.strip()[:96]))
            for m in SHIFT.finditer(code):
                out.append((rel, i, f"<< {m.group(2)}", code.strip()[:96]))
    return sorted(set(out), key=lambda f: (f[0], f[1], f[2]))

def reason(rel, what):
    if (rel, what) in DECLARED: return DECLARED[(rel, what)]
    for fre, wre, why in PATTERNS:
        if re.search(fre, rel) and re.search(wre, what): return why
    return None

def main():
    found = findings()
    undeclared = [f for f in found if reason(f[0], f[2]) is None]
    if "--list" in sys.argv:
        for rel, ln, what, text in found:
            print(f"{rel}:{ln}  {what:22} {reason(rel, what) or 'UNDECLARED'}")
    print(f"no_caps: {len(found)} findings, {len(found) - len(undeclared)} declared, {len(undeclared)} undeclared")
    if undeclared:
        for rel, ln, what, text in undeclared:
            print(f"  UNDECLARED {rel}:{ln}  {what}   {text}")
        print("  a new hardcoded limit: derive it from the data, or declare it above with a reason")
        return 1
    print("no_caps: OK (every fixed-size scratch and numeric guard is structural or has a stated reason)")
    return 0

if __name__ == "__main__":
    sys.exit(main())
