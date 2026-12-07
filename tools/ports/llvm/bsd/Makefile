# tools/ports/llvm/bsd/Makefile: build clang + lld with bmake, no CMake/Ninja.
#
# This is how uBixOS builds its own compiler (self-hosting Stage 1).  The rules
# are in ${ARCH}/Makefile.gen, generated on a host from a configure-only CMake
# tree by ninja2bmake.py (see regen.sh and README.md).  The same recipe runs
# two ways:
#
#   on the Mac (cross)   bmake -C tools/ports/llvm/bsd -j6
#       Uses Homebrew clang@18 and the host tblgens from regen.sh.  This is the
#       quick check that Makefile.gen is complete before a long in-OS run.
#
#   inside uBixOS        bmake -C /usr/src/tools/ports/llvm/bsd -j2
#       Uses the on-device clang/ld.lld.  It first builds llvm-min-tblgen,
#       llvm-tblgen and clang-tblgen for uBixOS and runs those.  Needs the LLVM
#       source at /usr/src/llvm and the C++ runtime at /usr/lib/llvm-rt (both
#       staged by stage-image.sh).
#
# Output: ${LLVM_OBJTOP}/bin/{clang,lld,ld.lld,llvm-ar,llvm-ranlib,llvm-objcopy,llvm-nm}.
# `install` copies them, stripped, plus clang's resource headers to ${DESTDIR}
# (on the host, build/<arch>/usr, which bmake image puts on the image).

ARCH ?= ${TARGET:Uaarch64}
TARGET_ARCH ?= ${ARCH}
GENDIR := ${.CURDIR}/${ARCH}

.if !exists(${GENDIR}/Makefile.gen)
.error No generated recipe for ${ARCH}: run tools/ports/llvm/bsd/regen.sh ${ARCH} on a host
.endif

_LLVM18 = /opt/homebrew/opt/llvm@18/bin
.if exists(${_LLVM18}/clang) && !defined(UBIX_NATIVE)
# ---- host cross build (Mac) ------------------------------------------------
SRCTOP     := ${.CURDIR:H:H:H:H}
_WRK        = ${SRCTOP}/build/ports/llvm-18.1.8
LLVM_SRCTOP ?= ${_WRK}
LLVM_RT     ?= ${_WRK}/build-rt-${ARCH}
LLVM_STUBLIBS ?= ${_WRK}/musl-stublibs
TBLGEN_BIN  ?= ${_WRK}/build-host/bin
TBLGEN_PRE  ?= ${TBLGEN_BIN}
UBIX_SRCTOP ?= ${SRCTOP}
UBIX_OBJTOP ?= ${SRCTOP}/build/${ARCH}
LIBGCC_DIR  != ls -d /opt/homebrew/opt/${ARCH}-elf-gcc/lib/gcc/${ARCH}-elf/* | head -1
LLVM_CC      = ${_LLVM18}/clang
LLVM_CXX     = ${_LLVM18}/clang++
LLVM_BINDIR  = ${_LLVM18}
LLVM_OBJTOP ?= ${SRCTOP}/build/${ARCH}/llvm-stage1
# `install` stages here, as build.sh does: mkimage.sh copies build/<arch>/usr.
DESTDIR     ?= ${SRCTOP}/build/${ARCH}/usr
.else
# ---- inside uBixOS ---------------------------------------------------------
LLVM_SRCTOP ?= /usr/src/llvm
LLVM_RT     ?= /usr/lib/llvm-rt
LLVM_STUBLIBS ?= ${LLVM_RT}/stub
# Built here first; TBLGEN_PRE is relative so each tblgen run depends on the
# rule that links that tblgen.
TBLGEN_BIN  ?= ${LLVM_OBJTOP}/bin
TBLGEN_PRE  ?= bin
UBIX_SRCTOP ?= /usr/src
# A small tree with the musl startup files, libc.a and generated headers, laid
# out as the host's build/${ARCH} is (stage-image.sh fills it).
UBIX_OBJTOP ?= ${LLVM_RT}/ubix
LIBGCC_DIR  ?= /lib
# --no-default-config: /usr/bin/clang++.cfg points c++ at the *installed*
# libc++; a recipe names its own headers and libraries, and the installed copy
# shadows them (libc++'s #include_next <wchar.h> then never reaches musl's).
LLVM_CC      = clang --no-default-config
LLVM_CXX     = clang --no-default-config --driver-mode=g++
LLVM_BINDIR  = /usr/bin
LLVM_OBJTOP ?= /usr/obj/${ARCH}/llvm-stage1
# No default in-OS: replacing the running /usr/bin/clang is a deliberate step.
DESTDIR     ?=
.endif

LLVM_AR     ?= ${LLVM_BINDIR}/llvm-ar
LLVM_RANLIB ?= ${LLVM_BINDIR}/llvm-ranlib
LLVM_GEN     = ${GENDIR}/gen

PRODUCTS = bin/clang bin/lld bin/llvm-ar bin/llvm-ranlib bin/llvm-objcopy bin/llvm-nm

_VARS = ARCH LLVM_SRCTOP LLVM_RT LLVM_STUBLIBS TBLGEN_BIN TBLGEN_PRE UBIX_SRCTOP \
	UBIX_OBJTOP LIBGCC_DIR LLVM_CC LLVM_CXX LLVM_BINDIR LLVM_OBJTOP LLVM_AR \
	LLVM_RANLIB LLVM_GEN GENDIR DESTDIR

.MAIN: all

# Build from inside ${LLVM_OBJTOP}: Makefile.gen's targets are relative to it.
all tblgens install clean-objs: .PHONY
	@mkdir -p ${LLVM_OBJTOP}
	@cd ${LLVM_OBJTOP} && ${MAKE} ${.MAKEFLAGS:M-n} -f ${.CURDIR}/Makefile.inner \
	    ${_VARS:@v@${v}='${${v}}'@} ${.TARGET:S/^all$/products/}

# Build the targets named in T (relative to LLVM_OBJTOP) and nothing else,
# e.g. bmake one T=lib/Analysis/CMakeFiles/LLVMAnalysis.dir/ScalarEvolution.cpp.o
one: .PHONY
	@mkdir -p ${LLVM_OBJTOP}
	@cd ${LLVM_OBJTOP} && ${MAKE} ${.MAKEFLAGS:M-n} -f ${.CURDIR}/Makefile.inner \
	    ${_VARS:@v@${v}='${${v}}'@} ${T}

show-config: .PHONY
.for v in ${_VARS}
	@echo "${v} = ${${v}}"
.endfor
