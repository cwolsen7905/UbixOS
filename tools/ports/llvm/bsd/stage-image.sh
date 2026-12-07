#!/bin/sh
# stage-image.sh: put what an in-OS clang build needs into an image's UbixFS pool.
#
# Run on the host after `bmake image` and `bmake stage-src` (which stages /usr/src,
# including this recipe and its generated <arch>/ directory):
#
#   sh tools/ports/llvm/bsd/stage-image.sh [image] [arch]
#
# It stages:
#   /usr/src/llvm        the LLVM source files the recipe reads, listed in
#                        <arch>/srcfiles.txt (taken from the depfiles of a host
#                        check build, so it is exact: ~1/10 of llvm-project);
#   /usr/lib/llvm-rt     the full libc++/libc++abi/libunwind (headers + static
#                        libs) that clang links against, empty libm/librt/...
#                        stubs (musl folds them into libc), and ubix/: musl's
#                        crt1.o/crti.o/crtn.o, libc.a and generated headers, laid
#                        out as the host's build/<arch> is.
#
# Environment, for an image built entirely from in-OS output (tools/selfhost.sh):
#   RT_INSTALL=dir   take libc++/libc++abi/libunwind headers, libs and the stub
#                    archives from an `rt install` tree instead of the host's
#                    runtimes build;
#   UBIX_BUILD=dir   take musl's crt files, libc.a and generated headers from
#                    this world build dir (default build/<arch>).
#
# The pool must have room for the source and the objects (~130 MB source, ~1.1 GB objects): build the image with
# POOL_SIZE_MB=6150 POOL_FS_MB=6144 (see README.md).
#
# Like stage-src.sh, ubfs cpr is not crash-atomic: let it finish.
set -e
IMG=${1:-ubixos-arm.img}
ARCH=${2:-aarch64}
BSD=$(cd "$(dirname "$0")" && pwd)
SRCTOP=$(cd "${BSD}/../../../.." && pwd)
WRKSRC=${SRCTOP}/build/ports/llvm-18.1.8
RTBLD=${RT_INSTALL:-${WRKSRC}/build-rt-${ARCH}}
UBIX_BUILD=${UBIX_BUILD:-${SRCTOP}/build/${ARCH}}
UBFS=${UBFS:-${SRCTOP}/tools/ubixfs/ubfs}
# The union of what the clang (bsd), C++ runtime (rt) and compiler-rt (crt)
# recipes read, so all three can be rebuilt in-OS.
LIST=${BSD}/${ARCH}/srcfiles.txt
LISTS="${LIST} ${BSD}/../rt/${ARCH}/srcfiles.txt ${BSD}/../crt/${ARCH}/srcfiles.txt"
STAGE=${STAGE_DIR:-${SRCTOP}/build/${ARCH}/llvm-stage}

[ -f "${IMG}" ] || { echo "stage-image: image not found: ${IMG}" >&2; exit 1; }
for _l in ${LISTS}; do
	[ -f "${_l}" ] || { echo "stage-image: ${_l} missing (run mksrclist.sh after a host check build)" >&2; exit 1; }
done
[ -f "${RTBLD}/lib/libc++.a" ] || { echo "stage-image: no libc++ for ${ARCH} (run regen.sh)" >&2; exit 1; }
[ -x "${UBFS}" ] || (cd "${SRCTOP}/tools/ubixfs" && bmake ubfs >/dev/null)

POOL_OFF=$(python3 - "${IMG}" <<'PY'
import sys, struct
mbr = open(sys.argv[1], 'rb').read(512)
for i in range(4):
    e = mbr[446 + i * 16: 446 + (i + 1) * 16]
    if e[4] == 0x9C:
        print(struct.unpack('<I', e[8:12])[0] * 512)
        break
PY
)
[ -n "${POOL_OFF}" ] || { echo "stage-image: no UbixFS pool partition in ${IMG}" >&2; exit 1; }
POOL="${IMG}@${POOL_OFF}"

# Assemble on the host first, then copy each tree in with one cpr.
rm -rf "${STAGE}"
mkdir -p "${STAGE}/src" "${STAGE}/rt/lib" "${STAGE}/rt/stub" "${STAGE}/rt/include" \
	"${STAGE}/rt/ubix/lib" "${STAGE}/rt/ubix/obj/musl/lib" "${STAGE}/rt/ubix/obj/musl/obj"
sort -u ${LISTS} > "${STAGE}/srcfiles.all"
(cd "${WRKSRC}" && rsync -a --files-from="${STAGE}/srcfiles.all" ./ "${STAGE}/src/")
# Apache-2.0 WITH LLVM-exception: redistributing the source (and the binaries
# built from it) must carry the license.  srcfiles.txt only lists what the build
# reads, so add each staged subproject's LICENSE.TXT, plus the top-level one.
cp "${WRKSRC}/LICENSE.TXT" "${STAGE}/src/LICENSE.TXT"
for _p in llvm clang lld libcxx libcxxabi libunwind compiler-rt cmake third-party; do
	[ -f "${WRKSRC}/${_p}/LICENSE.TXT" ] && [ -d "${STAGE}/src/${_p}" ] &&
		cp "${WRKSRC}/${_p}/LICENSE.TXT" "${STAGE}/src/${_p}/LICENSE.TXT"
done

cp -R "${RTBLD}/include/c++" "${STAGE}/rt/include/"
mkdir -p "${STAGE}/rt/licenses"
for _p in libcxx libcxxabi libunwind; do
	cp "${WRKSRC}/${_p}/LICENSE.TXT" "${STAGE}/rt/licenses/${_p}.LICENSE.TXT"
done
cp "${RTBLD}"/lib/libc++.a "${RTBLD}"/lib/libc++abi.a "${RTBLD}"/lib/libunwind.a "${STAGE}/rt/lib/"
if [ -n "${RT_INSTALL}" ]; then
	cp "${RT_INSTALL}"/stub/*.a "${STAGE}/rt/stub/"
else
	cp "${WRKSRC}"/musl-stublibs/*.a "${STAGE}/rt/stub/"
fi
_musl=${UBIX_BUILD}/obj/musl
cp "${_musl}"/lib/crt1.o "${_musl}"/lib/crti.o "${_musl}"/lib/crtn.o "${STAGE}/rt/ubix/obj/musl/lib/"
cp "${UBIX_BUILD}/lib/libc.a" "${STAGE}/rt/ubix/lib/"
cp -R "${_musl}/obj/include" "${STAGE}/rt/ubix/obj/musl/obj/"

echo "stage-image: $(wc -l < "${STAGE}/srcfiles.all") source files ($(du -sh "${STAGE}/src" | cut -f1)), runtime $(du -sh "${STAGE}/rt" | cut -f1)"
"${UBFS}" mkdir "${POOL}" /usr/src/llvm >/dev/null 2>&1 || true
for d in "${STAGE}"/src/*; do
	if [ -d "${d}" ]; then
		"${UBFS}" cpr "${d}" "${POOL}:/usr/src/llvm/$(basename "${d}")"
	else
		"${UBFS}" cp "${d}" "${POOL}:/usr/src/llvm/$(basename "${d}")"
	fi
done
"${UBFS}" mkdir "${POOL}" /usr/lib/llvm-rt >/dev/null 2>&1 || true
for d in "${STAGE}"/rt/*; do
	"${UBFS}" cpr "${d}" "${POOL}:/usr/lib/llvm-rt/$(basename "${d}")"
done
echo "stage-image: staged /usr/src/llvm and /usr/lib/llvm-rt into ${IMG}"
