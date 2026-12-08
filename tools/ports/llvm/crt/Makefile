# tools/ports/llvm/crt/Makefile: build compiler-rt's builtins with bmake.
#
# The compiler support library (__udivti3, soft-float helpers, outline atomics,
# ...) every link pulls in with -lgcc.  Until now /lib/libgcc.a was GCC's, copied
# from the host cross toolchain; this builds LLVM's equivalent from source, so
# it can be built inside uBixOS.  It is installed as libgcc.a (and libgcc_s.a,
# for ld's --as-needed -lgcc_s), as FreeBSD installs compiler-rt.
#
# Like ../bsd and ../rt, the rules are in ${ARCH}/Makefile.gen, generated on a
# host from a configure-only CMake tree by ../bsd/ninja2bmake.py (regen.sh).
#
#   on the Mac (cross)   bmake -C tools/ports/llvm/crt -j6
#   inside uBixOS        bmake -C /usr/src/tools/ports/llvm/crt -j2
#
# Output in ${LLVM_OBJTOP}: lib/linux/libclang_rt.builtins-${ARCH}.a.
# `install` copies it to ${DESTDIR}/libgcc.a and ${DESTDIR}/libgcc_s.a.

ARCH ?= ${TARGET:Uaarch64}
TARGET_ARCH ?= ${ARCH}
GENDIR := ${.CURDIR}/${ARCH}

.if !exists(${GENDIR}/Makefile.gen)
.error No generated compiler-rt recipe for ${ARCH}: run tools/ports/llvm/bsd/regen.sh ${ARCH} on a host
.endif

_LLVM18 = /opt/homebrew/opt/llvm@18/bin
.if exists(${_LLVM18}/clang) && !defined(UBIX_NATIVE)
# ---- host cross build (Mac) ------------------------------------------------
SRCTOP     := ${.CURDIR:H:H:H:H}
LLVM_SRCTOP ?= ${SRCTOP}/build/ports/llvm-18.1.8
UBIX_SRCTOP ?= ${SRCTOP}
UBIX_OBJTOP ?= ${SRCTOP}/build/${ARCH}
LLVM_CC      = ${_LLVM18}/clang
LLVM_CXX     = ${_LLVM18}/clang++
LLVM_BINDIR  = ${_LLVM18}
LLVM_OBJTOP ?= ${SRCTOP}/build/${ARCH}/llvm-crt
DESTDIR     ?= ${SRCTOP}/build/${ARCH}/llvm-crt-install
.else
# ---- inside uBixOS ---------------------------------------------------------
LLVM_SRCTOP ?= /usr/src/llvm
UBIX_SRCTOP ?= /usr/src
UBIX_OBJTOP ?= /usr/obj/${ARCH}
# --no-default-config: /usr/bin/clang++.cfg points c++ at the *installed*
# libc++; a recipe names its own headers and libraries, and the installed copy
# shadows them (libc++'s #include_next <wchar.h> then never reaches musl's).
LLVM_CC      = clang --no-default-config
LLVM_CXX     = clang --no-default-config --driver-mode=g++
LLVM_BINDIR  = /usr/bin
LLVM_OBJTOP ?= /usr/obj/${ARCH}/llvm-crt
# No default in-OS: replacing the running /lib/libgcc.a is a deliberate step.
DESTDIR     ?=
.endif

LLVM_AR     ?= ${LLVM_BINDIR}/llvm-ar
LLVM_RANLIB ?= ${LLVM_BINDIR}/llvm-ranlib
LLVM_GEN     = ${GENDIR}/gen

_VARS = ARCH LLVM_SRCTOP UBIX_SRCTOP UBIX_OBJTOP LLVM_CC LLVM_CXX LLVM_BINDIR \
	LLVM_OBJTOP LLVM_AR LLVM_RANLIB LLVM_GEN GENDIR DESTDIR

.MAIN: all

# Build from inside ${LLVM_OBJTOP}: Makefile.gen's targets are relative to it.
all install clean-objs: .PHONY
	@mkdir -p ${LLVM_OBJTOP}
	@cd ${LLVM_OBJTOP} && ${MAKE} ${.MAKEFLAGS:M-n} -f ${.CURDIR}/Makefile.inner \
	    ${_VARS:@v@${v}='${${v}}'@} ${.TARGET:S/^all$/products/}

show-config: .PHONY
.for v in ${_VARS}
	@echo "${v} = ${${v}}"
.endfor
