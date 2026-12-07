#!/bin/sh
# selfhost.sh: rebuild the whole uBixOS base system from /usr/src, inside uBixOS.
#
# Run this on uBixOS (not on a host).  Each stage builds into /usr/obj/<arch>
# with the toolchain the system is running, and every input the later stages
# link against comes from an earlier stage of this run, not from the host:
#
#   crt     compiler-rt builtins (our libgcc.a)     tools/ports/llvm/crt
#   world   musl + libraries + userland (sh, make, coreutils, ...), linked
#           against the crt stage's libgcc.a
#   kernel  the kernel
#   rt      libc++, libc++abi, libunwind, built against the world's musl
#                                                   tools/ports/llvm/rt
#   clang   clang + lld (+ llvm-ar/ranlib/objcopy/nm), linked against the world's
#           musl and the rt and crt stages          tools/ports/llvm/bsd
#
# Nothing in the running system is replaced: installing the result is a
# separate, deliberate step.  A stage that finished leaves a stamp, so a run
# that stops (or a crash) resumes at the stage that did not finish.
#
#   sh /usr/src/tools/selfhost.sh [stage ...]     default: all, in order
#
# Environment: ARCH (default aarch64), JOBS (parallel compiles, default 2).
ARCH=${ARCH:-aarch64}
JOBS=${JOBS:-2}
SRC=/usr/src
OBJ=/usr/obj/${ARCH}
OUT=${OBJ}/selfhost
LLVM=${SRC}/tools/ports/llvm
STAGES=${*:-crt world kernel rt clang}

mkdir -p "${OUT}"

# run_stage NAME COMMAND...: run COMMAND unless NAME is stamped; log to
# ${OUT}/NAME.log; stamp on success, stop the whole run on failure.
run_stage()
{
	_name=$1
	shift
	if [ -f "${OUT}/.done-${_name}" ]; then
		echo "SELFHOST ${_name} already done"
		return 0
	fi
	echo "SELFHOST ${_name} start $(date)"
	( "$@" ) > "${OUT}/${_name}.log" 2>&1
	_rc=$?
	if [ ${_rc} -ne 0 ]; then
		echo "SELFHOST ${_name} FAILED rc=${_rc} (see ${OUT}/${_name}.log)"
		exit 1
	fi
	touch "${OUT}/.done-${_name}"
	echo "SELFHOST ${_name} ok $(date)"
}

stage_crt()
{
	bmake -C ${LLVM}/crt -j${JOBS} ARCH=${ARCH} && \
	    bmake -C ${LLVM}/crt ARCH=${ARCH} install DESTDIR=${OUT}/lib
}

stage_world()
{
	cd ${SRC} && bmake world TARGET=${ARCH} OBJ_DIR=${OBJ} LIBGCC=${OUT}/lib/libgcc.a
}

stage_kernel()
{
	cd ${SRC} && bmake kernel TARGET=${ARCH} OBJ_DIR=${OBJ} LIBGCC=${OUT}/lib/libgcc.a
}

stage_rt()
{
	bmake -C ${LLVM}/rt -j${JOBS} ARCH=${ARCH} UBIX_OBJTOP=${OBJ} && \
	    bmake -C ${LLVM}/rt ARCH=${ARCH} UBIX_OBJTOP=${OBJ} install DESTDIR=${OUT}/llvm-rt
}

stage_clang()
{
	bmake -C ${LLVM}/bsd -j${JOBS} ARCH=${ARCH} \
	    LLVM_RT=${OUT}/llvm-rt LLVM_STUBLIBS=${OUT}/llvm-rt/stub \
	    UBIX_OBJTOP=${OBJ} LIBGCC_DIR=${OUT}/lib LLVM_OBJTOP=${OBJ}/llvm-stage2
}

for _s in ${STAGES}; do
	case ${_s} in
	crt | world | kernel | rt | clang) run_stage ${_s} stage_${_s} ;;
	*)
		echo "selfhost: unknown stage '${_s}'" >&2
		exit 2
		;;
	esac
done
echo "SELFHOST all done $(date)"
