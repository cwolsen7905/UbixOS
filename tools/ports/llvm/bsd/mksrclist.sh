#!/bin/sh
# mksrclist.sh: list the LLVM source files an in-OS build reads, from a host check build.
#
# After `bmake -C tools/ports/llvm/bsd all tblgens` on the host, every compile
# (-MD) and tblgen run (-d) has left a depfile naming the sources, headers and
# .td files it read.  Their union, plus the compile inputs themselves, is exactly
# what stage-image.sh must copy to /usr/src/llvm.  Writes <arch>/srcfiles.txt,
# relative to the llvm-project root.
#
#   sh tools/ports/llvm/bsd/mksrclist.sh [arch]
set -e
ARCH=${1:-aarch64}
BSD=$(cd "$(dirname "$0")" && pwd)
SRCTOP=$(cd "${BSD}/../../../.." && pwd)
WRKSRC=${SRCTOP}/build/ports/llvm-18.1.8
OBJ=${SRCTOP}/build/${ARCH}/llvm-stage1

[ -x "${OBJ}/bin/clang" ] || { echo "mksrclist: no host check build in ${OBJ}" >&2; exit 1; }
# Depfiles miss the inputs of tblgen runs that write none (llvm-min-tblgen's
# target-parser steps): also take every file Makefile.gen itself names.
{
	find "${OBJ}" -name '*.d' -type f -print0 | xargs -0 cat | tr ' \\' '\n\n' |
		sed -n "s#^${WRKSRC}/##p" | sed 's#:$##'
	grep -o -E '[$][{]LLVM_SRCTOP[}]/[^ :]+' "${BSD}/${ARCH}/Makefile.gen" |
		sed 's#^[$][{]LLVM_SRCTOP[}]/##'
} |
	grep -v -e '^$' -e '^build-' |
	python3 -c 'import os, sys; [print(os.path.normpath(l.strip())) for l in sys.stdin]' |
	sort -u |
	while read -r f; do [ -f "${WRKSRC}/${f}" ] && echo "${f}"; done > "${BSD}/${ARCH}/srcfiles.txt"
# Every listed path must exist (a stray depfile entry would break rsync).
missing=0
while read -r f; do
	[ -f "${WRKSRC}/${f}" ] || { echo "mksrclist: missing ${f}" >&2; missing=1; }
done < "${BSD}/${ARCH}/srcfiles.txt"
[ "${missing}" = 0 ] || exit 1
echo "mksrclist: $(wc -l < "${BSD}/${ARCH}/srcfiles.txt") files -> ${BSD}/${ARCH}/srcfiles.txt"
