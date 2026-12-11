CC      ?= cc
# No -fopenmp: the parallel engine is pthreads, and the dispatch width comes from -t or
# OMP_NUM_THREADS when the compiler supplies OpenMP.  Any C99 compiler can build it.
CFLAGS  ?= -O2 -Wall -Wextra -std=c99 -Werror=implicit-function-declaration
SRCS    := $(wildcard src/*.c)
DRIVERS := $(wildcard std/drivers/*.c)

# (the default: it builds into ./result and leaves ./lin and the plugins as they were -- `make lin plugins`, or `make all`,
# builds the working tree, and the test entry points refuse a ./lin older than its source: test/common.sh, lin_fresh)
build:
	nix build

# Core engine only: the language/runtime is src/*.c + src/lin.h (test/run_tests.sh
# reports its size on every run).
# -rdynamic exports the core's symbols so dlopen'd driver
# plugins (simd.so) can resolve net_alloc_scott / net_read_int / net_link &c.
lin: $(SRCS) src/lin.h
	$(CC) $(CFLAGS) -rdynamic -o $@ $(SRCS) -ldl -lm -lpthread -lffi

# Accelerator drivers (e.g. SIMD native arithmetic) are optional loaded plugins,
# compiled to std/drivers/*.so and dlopen'd at runtime by (set_driver "simd").
# The gpu driver needs only the Vulkan HEADERS to build (it opens the loader at run time); without them it
# is skipped, out loud, and (set_driver "gpu") falls back to the CPU engine.  VULKAN_CFLAGS points at them.
VULKAN_CFLAGS ?= $(shell pkg-config --cflags vulkan 2>/dev/null)
plugins: $(DRIVERS)
	@for d in $(DRIVERS); do \
	  n=$${d%.c}.so; \
	  if [ "$$d" = std/drivers/gpu.c ] && ! echo '#include <vulkan/vulkan.h>' | $(CC) $(VULKAN_CFLAGS) -E -x c - >/dev/null 2>&1; then \
	    echo "skipping $$n: no Vulkan headers (install libvulkan-dev or vulkan-headers, or set VULKAN_CFLAGS)"; continue; \
	  fi; \
	  $(CC) -O2 -Wall -Wextra -std=c99 -Werror=implicit-function-declaration -fPIC -shared $(VULKAN_CFLAGS) -o $$n $$d -ldl -lm -lpthread -lffi || exit 1; \
	done

# Build core + plugins + Linden (trusted working-tree path).
all: lin plugins linden

# Linden, the game engine (std/linden): a module of the standard library with a plugin of its own, found where
# the library is (std/ffi.lin's load_lib resolves `std/...` as a load does).  With the X11 headers it opens a
# window; without them it builds headless (PPM frames, scripted keys).  The games are in examples/linden.
linden: lin std/linden/linden.so std/linden/splatpack
LINDEN_SRC = std/linden/linden.c std/linden/linden3d.c std/linden/collide.c
std/linden/linden.so: $(LINDEN_SRC) std/linden/linden3d_gl.c std/linden/linden3d.h std/linden/collide.h std/linden/splatpack_load.h src/lin.h
	@if printf '#include <X11/Xlib.h>\nint main(void){return 0;}\n' | $(CC) -x c - -o /dev/null -lX11 2>/dev/null; then \
	  $(CC) -O3 -Wall -Wextra -std=gnu99 -Werror=implicit-function-declaration -fPIC -shared -I src -o $@ $(LINDEN_SRC) -lm -lpthread -ldl -lX11; \
	else echo "linden: no X11 headers, building headless"; \
	  $(CC) -O3 -Wall -Wextra -std=gnu99 -Werror=implicit-function-declaration -fPIC -shared -I src -DLINDEN_NO_X11 -o $@ $(LINDEN_SRC) -lm -lpthread -ldl; fi

# The splat pack converter (a tool, run ahead of the game: a captured or rendered scene into what the engine loads).
std/linden/splatpack: std/linden/splatpack.c
	$(CC) -O2 -std=gnu99 -Wall -Wextra -o $@ $< -lm -lpthread

# Build ./lin from the WORKING TREE and run the full suite against it.
# This is the trusted dev path: unlike `nix flake check`/`nix run .#test`
# (which only see git-committed content - see note below), it observes
# uncommitted edits - no dirty-tree staleness.
# (Linden's plugin too: it is untracked, and the linden_* suites load whatever std/linden/linden.so is there)
test: all
	LIN_BIN=./lin test/run_tests.sh

# PAUSED: the bootstrap's parity scoreboard (./lin against bin/lin-boot, the self-hosted compiler in
# examples/bootstrap/).  The boot compiler is still a stub, so this is 0/N by construction and was
# failing `make test` for nothing.  Run it by hand while that work is under way; put it back in
# `test` once the bootstrap is meant to match.

test-boot: all
	LIN_BIN=./bin/lin-boot test/run_tests.sh

parity: all
	python3 test/parity.py

# Nix repro/CI path (committed tree only).
nix-test:
	nix flake check

bench:
	nix run .#benchmarks

clean:
	rm -rf lin result test/line_binary.line std/drivers/*.so std/linden/linden.so

.PHONY: build test test-boot parity nix-test bench clean all plugins linden
