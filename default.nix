{ pkgs ? import <nixpkgs> {} }:

# The ONE build recipe for Lin.  flake.nix, shell.nix and `nix-build default.nix` all come through
# here, and that is deliberate: the flake used to carry its own copy, and the two had drifted --
# the flake built a Vulkan shader while this file did not, and this file set NIX_CFLAGS_COMPILE while the flake did not.  Same source, two
# different artifacts, depending on which entry point you used.  Anything that builds Lin goes
# through this file; adding a build step in only one place is the bug this prevents.
pkgs.stdenv.mkDerivation {
  pname = "lin";
  version = "0.1.0";
  src = ./.;

  # libffi is what makes an FFI call dynamic: the driver builds the call interface from the argument
  # kinds, so the ARITY is a runtime count and nothing enumerates it (std/drivers/readback.c).
  # X11 is what gives Linden (examples/linden) a window; without it the plugin builds headless.
  buildInputs = [ pkgs.libffi ] ++ pkgs.lib.optional pkgs.stdenv.isLinux pkgs.xorg.libX11;
  nativeBuildInputs = [ pkgs.makeWrapper pkgs.vulkan-headers pkgs.vulkan-loader pkgs.glslang ];

  # Vulkan headers so the gpu driver (std/drivers/gpu.c) compiles against the real ABI; it opens the loader
  # at run time, and compiles its shaders -- the net reducer's and every loop's -- with glslangValidator then.
  NIX_CFLAGS_COMPILE = "-I${pkgs.vulkan-headers}/include";

  # NOTE: this recipe is deliberately NOT delegated to the Makefile, which spells the same commands
  # out for `make all` / `make test`.  It was tried and reverted on a measurement: `make lin plugins`
  # builds a binary that links libgomp but leaves libgomp.so.1 out of the derivation's closure, so the
  # artifact dies at startup with "error while loading shared libraries: libgomp.so.1" and every suite
  # reports 0 of N assertions.  Invoking $CC directly is what makes the Nix gcc wrapper register the
  # OpenMP runtime as a runtime dependency.  Deduplicating two copies of a flag list is not worth a
  # binary that cannot start; a future attempt has to solve the closure question first.
  buildPhase = ''
    runHook preBuild
    $CC -O2 -Wall -Wextra -std=c99 -fopenmp -rdynamic -o lin src/*.c -ldl -lm -lpthread -lffi
    for d in std/drivers/*.c; do
      $CC -O2 -Wall -Wextra -std=c99 -fopenmp -fPIC -shared \
        -I${pkgs.vulkan-headers}/include \
        -o "''${d%.c}.so" "$d" -ldl -lm -lpthread -lffi
    done
    # Linden, the game engine: a window where X11 is, headless (PPM frames, scripted keys) where not --
    # the Makefile's own probe, so the two builds decide alike.
    if printf '#include <X11/Xlib.h>\nint main(void){return 0;}\n' | $CC -x c - -o /dev/null -lX11 2>/dev/null; then
      $CC -O2 -Wall -Wextra -std=gnu99 -fPIC -shared -I src -o examples/linden/linden.so examples/linden/linden.c examples/linden/linden3d.c -lm -lpthread -lX11
    else
      $CC -O2 -Wall -Wextra -std=gnu99 -fPIC -shared -I src -DLINDEN_NO_X11 -o examples/linden/linden.so examples/linden/linden.c examples/linden/linden3d.c -lm -lpthread
    fi
    runHook postBuild
  '';

  installPhase = ''
    runHook preInstall
    mkdir -p $out/bin $out/share/lin/std
    cp lin $out/bin/
    cp -r std/* $out/share/lin/std/
    # The games load their plugin by a path relative to where they are run from (examples/linden/linden.so),
    # so they are installed with it, and `lin-linden` runs one from there.
    mkdir -p $out/share/lin/examples/linden
    cp examples/linden/*.lin examples/linden/README.md examples/linden/linden.so $out/share/lin/examples/linden/
    # The function compiler (std/drivers/fn.c) emits C and compiles it at run time, so the C compiler is
    # part of the runtime closure; without one it declines and the net computes the same values, slower.
    # Likewise a loop it writes as a GPU kernel is compiled by glslangValidator and run through the Vulkan
    # loader (std/drivers/gpu.c, KERNELS): both are found here, the device's own driver from the system.
    wrapProgram $out/bin/lin \
      --set-default LIN_STD "$out/share/lin/std/std.lin" \
      --set-default LIN_STD_DIR "$out/share/lin/std" \
      --prefix PATH : ${pkgs.stdenv.cc}/bin \
      --suffix PATH : ${pkgs.glslang}/bin \
      --suffix LD_LIBRARY_PATH : ${pkgs.vulkan-loader}/lib
    # `lin-linden [wisps|leaves|three|courtyard]`: a game, run from where its plugin path resolves.
    cat > $out/bin/lin-linden <<EOF
    #!${pkgs.runtimeShell}
    cd $out/share/lin && exec $out/bin/lin "examples/linden/\''${1:-wisps}.lin"
    EOF
    chmod +x $out/bin/lin-linden
    runHook postInstall
  '';

  meta = {
    description = "Lin programming language runtime and compiler";
    homepage = "https://github.com/falconnor4/Lin";
  };
}
