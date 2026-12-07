# Building clang inside uBixOS (self-hosting Stage 1)

The in-OS clang has rebuilt the world and the kernel since W-007, but clang
itself is still cross-built on a Mac by CMake and Ninja (`../build.sh`).
uBixOS has no CMake, Ninja or Python, so this directory is a **bmake recipe for
clang and lld** that runs inside uBixOS, the way FreeBSD builds clang in its
base system (`lib/clang/`).

The recipe is generated, not hand-written:

| File | Role |
|------|------|
| `ninja2bmake.py` | Reads the `build.ninja` of a configure-only CMake cross tree and writes bmake rules for every edge clang, lld and the tblgens need: tblgen runs, compiles, thin archives, links. Host paths become make variables; CMake-only steps become `cp` or are pre-generated. A host path left in the output is an error. |
| `regen.sh` | Host only. Builds the cross libc++ and the host tblgens if missing, configures the cross tree (options in step with `../build.sh`, minus the static analyzer, ARCMT and plugins), and runs the generator. |
| `<arch>/Makefile.gen` | The generated rules. Committed, so uBixOS never needs CMake. |
| `<arch>/gen/` | Files CMake writes at configure time (`llvm/Config/*.h`, `*.def`, the `*-driver.cpp` stubs) and the VCS version headers. |
| `Makefile`, `Makefile.inner` | Drive the recipe on the Mac (Homebrew clang@18, host tblgens) or in uBixOS (`clang`, `ld.lld`; builds `llvm-min-tblgen`, `llvm-tblgen`, `clang-tblgen` first). |
| `mksrclist.sh` | After a host check build, lists the LLVM source files that build read (from the compiler and tblgen depfiles) into `<arch>/srcfiles.txt`. |
| `stage-image.sh` | Copies those files to `/usr/src/llvm` and the C++ runtime to `/usr/lib/llvm-rt` in an image's UbixFS pool. |

## On the Mac: regenerate and check

```sh
bmake musl-libc TARGET=aarch64
bmake -C tools/ports/llvm extract
sh tools/ports/llvm/bsd/regen.sh aarch64        # rewrites aarch64/
bmake -C tools/ports/llvm/bsd -j6 all tblgens   # check build -> build/aarch64/llvm-stage1/bin/
sh tools/ports/llvm/bsd/mksrclist.sh aarch64    # rewrites aarch64/srcfiles.txt
```

Regenerate when the LLVM version, the projects or targets, or the CMake options
change. The check build is the cheap way to find a gap in `Makefile.gen` before
an in-OS run that takes hours.

## In uBixOS

```sh
# host
POOL_SIZE_MB=12300 POOL_FS_MB=12288 bmake image
bmake stage-src
sh tools/ports/llvm/bsd/stage-image.sh ubixos-arm.img aarch64
# uBixOS
bmake -C /usr/src/tools/ports/llvm/bsd -j2      # -> /usr/obj/aarch64/llvm-stage1/bin/
```

Products: `clang`, `lld` (+ `ld.lld`), `llvm-ar`, `llvm-ranlib`, `llvm-objcopy`,
`llvm-nm`, all static. The tblgens are built for uBixOS on the way.

## Status

aarch64 only so far; x86_64 is `regen.sh x86_64` plus its own check. Not yet run
in-OS end to end: see W-080 in `docs/WORK.md`.
