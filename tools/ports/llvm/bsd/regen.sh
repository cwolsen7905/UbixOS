#!/bin/sh
# regen.sh: regenerate tools/ports/llvm/{bsd,rt,crt}/<arch>/ (Makefile.gen + gen/) on a host.
#
# Run this when the LLVM version, the enabled projects/targets, or the CMake
# options change.  It needs the same host tools as build.sh (Homebrew llvm@18,
# cmake, ninja) but builds nothing big: the cross libc++ runtimes and the three
# host tblgens (both also used by the host check build), then a CMake *configure*
# of the uBixOS cross tree, which ninja2bmake.py turns into bmake rules.
#
#   sh tools/ports/llvm/bsd/regen.sh [aarch64|x86_64]
#
# Prereqs: musl built for the arch (bmake musl-libc TARGET=<arch>) and the LLVM
# source extracted (bmake -C tools/ports/llvm extract).
set -e
TARGET=${1:-aarch64}
BSD=$(cd "$(dirname "$0")" && pwd)
PORTDIR=$(dirname "${BSD}")
SRCTOP=$(cd "${PORTDIR}/../../.." && pwd)
WRKSRC=${SRCTOP}/build/ports/llvm-18.1.8
LLVM18=/opt/homebrew/opt/llvm@18/bin
HOSTBLD=${WRKSRC}/build-host
RTBLD=${WRKSRC}/build-rt-${TARGET}
CROSSBLD=${WRKSRC}/build-${TARGET}
J=${JOBS:-4}

[ -f "${WRKSRC}/.extracted" ] || { echo "regen: run 'bmake -C tools/ports/llvm extract' first" >&2; exit 1; }
[ -f "${SRCTOP}/build/${TARGET}/obj/musl/lib/crt1.o" ] ||
	{ echo "regen: run 'bmake musl-libc TARGET=${TARGET}' first" >&2; exit 1; }

# 1. Full libc++/libc++abi/libunwind for uBixOS (as build.sh step 1).
if [ ! -f "${RTBLD}/lib/libc++.a" ]; then
	echo "==> runtimes for ${TARGET}"
	cmake -G Ninja -S "${WRKSRC}/runtimes" -B "${RTBLD}" \
		-DCMAKE_TOOLCHAIN_FILE="${PORTDIR}/ubixos-clang-runtimes.cmake" \
		-DUBIXOS_SRCTOP="${SRCTOP}" -DUBIXOS_TARGET="${TARGET}" -DCMAKE_BUILD_TYPE=Release \
		-DLLVM_ENABLE_RUNTIMES="libcxx;libcxxabi;libunwind" \
		-DLIBCXX_ENABLE_THREADS=ON -DLIBCXX_ENABLE_LOCALIZATION=ON -DLIBCXX_ENABLE_WIDE_CHARACTERS=ON \
		-DLIBCXX_ENABLE_SHARED=OFF -DLIBCXXABI_ENABLE_SHARED=OFF -DLIBUNWIND_ENABLE_SHARED=OFF \
		-DLIBCXX_CXX_ABI=libcxxabi -DLIBCXXABI_USE_LLVM_UNWINDER=ON \
		-DLIBCXXABI_ENABLE_STATIC_UNWINDER=ON -DLIBCXX_HAS_MUSL_LIBC=ON \
		-DLIBCXXABI_HAS_CXA_THREAD_ATEXIT_IMPL=OFF \
		-DLLVM_INCLUDE_TESTS=OFF -DLIBCXX_INCLUDE_BENCHMARKS=OFF \
		-DLIBCXX_INCLUDE_TESTS=OFF -DLIBCXXABI_INCLUDE_TESTS=OFF >/dev/null
	ninja -j"${J}" -C "${RTBLD}"
fi
mkdir -p "${WRKSRC}/musl-stublibs"
for _l in m rt dl pthread util execinfo; do
	[ -f "${WRKSRC}/musl-stublibs/lib${_l}.a" ] || "${LLVM18}/llvm-ar" rcs "${WRKSRC}/musl-stublibs/lib${_l}.a"
done

# 2. Host tblgens (for the host check build; in-OS the recipe builds its own).
if [ ! -x "${HOSTBLD}/bin/clang-tblgen" ]; then
	echo "==> host tblgens"
	cmake -G Ninja -S "${WRKSRC}/llvm" -B "${HOSTBLD}" -DCMAKE_BUILD_TYPE=Release \
		-DLLVM_ENABLE_PROJECTS=clang -DLLVM_TARGETS_TO_BUILD="X86;AArch64" \
		-DLLVM_INCLUDE_TESTS=OFF -DLLVM_INCLUDE_BENCHMARKS=OFF \
		-DLLVM_ENABLE_RTTI=OFF -DLLVM_ENABLE_EH=OFF >/dev/null
	ninja -j"${J}" -C "${HOSTBLD}" llvm-tblgen clang-tblgen llvm-min-tblgen
fi

# 3. Configure (only) the cross tree.  Keep these options in step with build.sh;
#    the extra OFFs trim what an on-device compiler does not need.
echo "==> configure ${TARGET} cross tree"
cmake -G Ninja -S "${WRKSRC}/llvm" -B "${CROSSBLD}" \
	-DCMAKE_TOOLCHAIN_FILE="${PORTDIR}/ubixos-clang.cmake" \
	-DUBIXOS_SRCTOP="${SRCTOP}" -DUBIXOS_TARGET="${TARGET}" \
	-DCMAKE_BUILD_TYPE=Release -DCMAKE_INSTALL_PREFIX="${SRCTOP}/build/${TARGET}/usr" \
	-DLLVM_ENABLE_PROJECTS="clang;lld" -DLLVM_TARGETS_TO_BUILD="X86;AArch64" \
	-DLLVM_NATIVE_TOOL_DIR="${HOSTBLD}/bin" \
	-DLLVM_INCLUDE_TESTS=OFF -DLLVM_INCLUDE_BENCHMARKS=OFF \
	-DLLVM_ENABLE_RTTI=OFF -DLLVM_ENABLE_EH=OFF \
	-DLLVM_ENABLE_ZLIB=OFF -DLLVM_ENABLE_ZSTD=OFF -DLLVM_ENABLE_LIBXML2=OFF \
	-DLLVM_ENABLE_TERMINFO=OFF -DLLVM_ENABLE_LIBEDIT=OFF \
	-DHAVE_CXX_ATOMICS_WITHOUT_LIB=ON -DHAVE_CXX_ATOMICS64_WITHOUT_LIB=ON \
	-DHAVE_C_ATOMICS_WITHOUT_LIB=ON \
	-DLLVM_HOST_TRIPLE="${TARGET}-unknown-linux-musl" -DCLANG_DEFAULT_LINKER=lld \
	-DCLANG_ENABLE_STATIC_ANALYZER=OFF -DCLANG_ENABLE_ARCMT=OFF \
	-DCLANG_PLUGIN_SUPPORT=OFF >/dev/null

# 4. Generate.  Each --subst names a host path the recipe must not contain;
#    the Makefile gives the variables their host or in-OS values.
GCCLIB=$(ls -d /opt/homebrew/opt/${TARGET}-elf-gcc/lib/gcc/${TARGET}-elf/* | head -1)
python3 "${BSD}/ninja2bmake.py" --build "${CROSSBLD}" --out "${BSD}/${TARGET}" \
	--bootstrap-tool llvm-tblgen:llvm-min-tblgen:bin/llvm-tblgen \
	--pre-subst TBLGEN_PRE="${HOSTBLD}/bin" \
	--subst TBLGEN_BIN="${HOSTBLD}/bin" \
	--subst LLVM_RT="${RTBLD}" \
	--subst LLVM_STUBLIBS="${WRKSRC}/musl-stublibs" \
	--subst LLVM_SRCTOP="${WRKSRC}" \
	--subst UBIX_OBJTOP="${SRCTOP}/build/${TARGET}" \
	--subst UBIX_SRCTOP="${SRCTOP}" \
	--subst LIBGCC_DIR="${GCCLIB}" \
	--subst LLVM_CXX="${LLVM18}/clang++" \
	--subst LLVM_CC="${LLVM18}/clang" \
	--subst LLVM_BINDIR="${LLVM18}" \
	clang lld llvm-ar llvm-ranlib llvm-objcopy llvm-nm \
	llvm-tblgen clang-tblgen llvm-min-tblgen
echo "==> regenerated ${BSD}/${TARGET}"

# 5. The C++ runtime recipe (../rt/<arch>): libc++/libc++abi/libunwind from the
#    runtimes tree built in step 1, as real archives (they are installed).
python3 "${BSD}/ninja2bmake.py" --build "${RTBLD}" --out "${PORTDIR}/rt/${TARGET}" \
	--full-archives \
	--subst LLVM_SRCTOP="${WRKSRC}" \
	--subst UBIX_OBJTOP="${SRCTOP}/build/${TARGET}" \
	--subst UBIX_SRCTOP="${SRCTOP}" \
	--subst LLVM_CXX="${LLVM18}/clang++" \
	--subst LLVM_CC="${LLVM18}/clang" \
	--subst LLVM_BINDIR="${LLVM18}" \
	lib/libc++.a lib/libc++abi.a lib/libunwind.a
echo "==> regenerated ${PORTDIR}/rt/${TARGET}"

# 6. compiler-rt builtins (../crt/<arch>): LLVM's libgcc, installed as libgcc.a.
#    Configure-only, like step 3; the recipe builds it.
CRTBLD=${WRKSRC}/build-crt-${TARGET}
cmake -G Ninja -S "${WRKSRC}/compiler-rt" -B "${CRTBLD}" \
	-DCMAKE_TOOLCHAIN_FILE="${PORTDIR}/ubixos-clang-runtimes.cmake" \
	-DUBIXOS_SRCTOP="${SRCTOP}" -DUBIXOS_TARGET="${TARGET}" -DCMAKE_BUILD_TYPE=Release \
	-DLLVM_CMAKE_DIR="${WRKSRC}/llvm/cmake/modules" \
	-DCOMPILER_RT_BUILD_BUILTINS=ON -DCOMPILER_RT_BUILD_CRT=OFF \
	-DCOMPILER_RT_BUILD_SANITIZERS=OFF -DCOMPILER_RT_BUILD_XRAY=OFF \
	-DCOMPILER_RT_BUILD_LIBFUZZER=OFF -DCOMPILER_RT_BUILD_PROFILE=OFF \
	-DCOMPILER_RT_BUILD_MEMPROF=OFF -DCOMPILER_RT_BUILD_ORC=OFF \
	-DCOMPILER_RT_DEFAULT_TARGET_ONLY=ON -DCOMPILER_RT_INCLUDE_TESTS=OFF \
	-DCMAKE_C_COMPILER_WORKS=1 -DCMAKE_ASM_COMPILER_WORKS=1 >/dev/null
python3 "${BSD}/ninja2bmake.py" --build "${CRTBLD}" --out "${PORTDIR}/crt/${TARGET}" \
	--full-archives \
	--subst LLVM_SRCTOP="${WRKSRC}" \
	--subst UBIX_OBJTOP="${SRCTOP}/build/${TARGET}" \
	--subst UBIX_SRCTOP="${SRCTOP}" \
	--subst LLVM_CXX="${LLVM18}/clang++" \
	--subst LLVM_CC="${LLVM18}/clang" \
	--subst LLVM_BINDIR="${LLVM18}" \
	"lib/linux/libclang_rt.builtins-${TARGET}.a"
echo "==> regenerated ${PORTDIR}/crt/${TARGET}"
