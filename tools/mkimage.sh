#!/bin/sh
# mkimage.sh — build an MBR disk image for the 64-bit ports (aarch64 + x86_64).
#
# Partition layout (shared by the two 64-bit arches this script serves):
#   FAT32 (type 0x0C)  — BOOT ONLY.  Carries the kernel for GRUB-style boot.
#                        aarch64/x86_64 here are loaded by QEMU (-kernel), so in
#                        practice the FAT holds only /boot/kernel/kernel (and is
#                        empty if no kernel was built).  It is NO LONGER a
#                        fallback world root — the UbixFS pool is the sole
#                        content store now (kernel boot.c prefers the pool as /).
#   swap  (type 0x82)  — raw swap.
#   UbixFS pool (0x9C) — the native CoW root the kernel mounts at "/".  Built
#                        DIRECTLY from build/${ARCH}/ + the asset sources; it is
#                        no longer mirrored out of the FAT.
#
# The FAT partition is also the UEFI ESP: \EFI\BOOT\BOOT{X64,AA64}.EFI plus the
# ELF kernel at \EFI\BOOT\kernel (docs/design/ci-images.md), so the image boots in
# any UEFI firmware with no QEMU -kernel.  Same layout on both arches.
#
# Requires mtools (brew install mtools).  Run after `bmake world TARGET=aarch64`.
#
# Usage: tools/mkimage.sh [image] [build-dir]
#   LOADER=path     UEFI loader to install (default ${BUILD}/boot/BOOT{X64,AA64}.EFI)
#   NO_LOADER=1     build without a loader (QEMU -kernel / U-Boot only images)
#   REQUIRE_LOADER=1  fail instead of continuing when the loader/kernel is missing (CI)
#   FAT_SIZE_MB, POOL_SIZE_MB, POOL_FS_MB   override the partition sizes
#   LIBGCC=path     compiler support library for /lib/libgcc.a (default: the
#                   cross gcc's; tools/selfhost.sh builds compiler-rt's in-OS)
set -e

# ARCH selects the world build dir + the musl dynamic-linker soname.  Defaults to
# aarch64 (this script's original target); the x86_64 port reuses the identical
# layout (PVH -kernel + virtio-blk), passing ARCH=x86_64.
ARCH=${ARCH:-aarch64}
IMG=${1:-ubixos-arm.img}
BUILD=${2:-build/${ARCH}}
# MBR-partitioned layout: FAT32 (boot only) + swap + UbixFS pool (the native CoW
# root the kernel mounts at /).  The kernel is loaded by QEMU (-kernel), so FAT
# is not a boot partition here — it is boot-only parity for the GRUB path.
FAT_SIZE_MB=${FAT_SIZE_MB:-128}  # FAT32 partition (type 0x0C) — the UEFI ESP + boot files
SWAP_SIZE_MB=256    # raw swap partition (type 0x82)
POOL_SIZE_MB=${POOL_SIZE_MB:-3080}   # UbixFS pool partition (type 0x9C) — the raw root /
POOL_FS_MB=${POOL_FS_MB:-3072}     # pool filesystem size inside that partition (self-hosting: world + src + tools)
SIZE_MB=$(( 1 + FAT_SIZE_MB + SWAP_SIZE_MB + POOL_SIZE_MB + 4 ))

# Image profile (docs/design/console-and-arch-convergence-plan.md Phase 4):
#   desktop — full graphical stack (views + objGFX + vlogin + apps).
#   base    — headless/IoT/safe-mode: CLI world only, no compositor.  The kernel
#             branches on /usr/sbin/views being present, so a base image (no views)
#             boots straight to the text-console login.
PROFILE="${PROFILE:-desktop}"
# Binaries that belong only to the desktop profile (skipped for base).
DESKTOP_BINS=" views vlogin diskutil vdoom tessera cubitaire nsfb settings nsfbtest fbtest "
echo "mkimage: profile=${PROFILE}"

if [ ! -f "${BUILD}/lib/libc.so" ]; then
	echo "mkimage: ${BUILD}/lib/libc.so missing — run 'bmake world TARGET=${ARCH}' first" >&2
	exit 1
fi

echo "mkimage: creating ${SIZE_MB} MB MBR image ${IMG} (FAT ${FAT_SIZE_MB} + swap ${SWAP_SIZE_MB} + pool ${POOL_SIZE_MB} MB)"
rm -f "${IMG}"
# Sparse allocation: count=0 seek=N writes no data but extends the file to N MiB.
# Blocks materialize only where the later steps actually write (MBR, FAT, pool),
# so the empty pool tail stays a hole — far less IO than zeroing the whole image.
# (Sparse files require APFS; HFS+ would silently allocate the full size.)
# bs is spelled in bytes: BSD dd accepts "1m", GNU dd does not (it wants "1M").
dd if=/dev/zero of="${IMG}" bs=1048576 count=0 seek=${SIZE_MB}

# ── MBR partition table: FAT32 (0x0C) + swap (0x82) + UbixFS pool (0x9C) ──────
# Identical scheme to the legacy i386 image (frozen on releng/2) so the kernel's
# partition parser + raw pool vdev behave the same on both arches.  Stash the pool's start
# LBA for the dd-into-partition step below.
python3 - "${IMG}" "${FAT_SIZE_MB}" "${SWAP_SIZE_MB}" "${POOL_SIZE_MB}" <<'PYEOF'
import sys, struct
img_path    = sys.argv[1]
fat_size_mb = int(sys.argv[2])
SECTOR = 512; HEADS = 16; SECTS = 63
def lba_to_chs(lba):
    c = lba // (HEADS * SECTS); h = (lba // SECTS) % HEADS; s = (lba % SECTS) + 1
    return (h, s | ((min(c,1023) & 0x300) >> 2), min(c,1023) & 0xFF)
fat_start   = 2048
fat_sectors = fat_size_mb * 1024 * 1024 // SECTOR
fat_end     = fat_start + fat_sectors - 1
swap_start  = fat_end + 1
swap_end    = swap_start + int(sys.argv[3]) * 1024 * 1024 // SECTOR - 1
pool_start  = swap_end + 1
pool_end    = pool_start + int(sys.argv[4]) * 1024 * 1024 // SECTOR - 1
fat_entry  = struct.pack('<BBBBBBBBII',
    0x80, *lba_to_chs(fat_start),  0x0C, *lba_to_chs(fat_end),  fat_start,  fat_sectors)
swap_entry = struct.pack('<BBBBBBBBII',
    0x00, *lba_to_chs(swap_start), 0x82, *lba_to_chs(swap_end),  swap_start, swap_end - swap_start + 1)
pool_entry = struct.pack('<BBBBBBBBII',
    0x00, *lba_to_chs(pool_start), 0x9C, *lba_to_chs(pool_end),  pool_start, pool_end - pool_start + 1)
with open(img_path, 'r+b') as f:
    f.seek(446)
    f.write(fat_entry); f.write(swap_entry); f.write(pool_entry)
    f.write(b'\x00' * 16)   # slot 3 unused
    f.write(b'\x55\xAA')
with open(img_path + '.poollba', 'w') as g:
    g.write(str(pool_start))
print(f"  FAT32: LBA {fat_start}-{fat_end} ({fat_size_mb} MB, type 0x0C)")
print(f"  Swap:  LBA {swap_start}-{swap_end} (type 0x82)")
print(f"  Pool:  LBA {pool_start}-{pool_end} (type 0x9C)")
PYEOF
POOL_LBA=$(cat "${IMG}.poollba"); rm -f "${IMG}.poollba"

# Format the FAT32 partition (partition 1 begins at LBA 2048 = 1 MB).
mformat -i "${IMG}@@1M" -F ::

# ── FAT is the boot partition and the UEFI ESP ───────────────────────────────
# UEFI: the loader at the removable-media path plus the ELF kernel beside it
# (the loader's \EFI\BOOT\kernel search path).  Both arches, identical layout.
# Legacy: aarch64 also carries the FLAT Image (boot/kernel.img — arm64 Image
# header at byte 0) at /kernel/kernel for U-Boot's `booti`, matching how the Pi
# firmware loads kernel8.img.  The OS mounts this FAT at /boot, so the flat
# Image is at the FAT root (/boot/kernel/kernel on-device), not under boot/.
# The QEMU `-kernel` dev fast-path uses the ELF directly.  The world lives in
# the UbixFS pool below.
case "${ARCH}" in
aarch64) LOADER_NAME=BOOTAA64.EFI ;;
x86_64)  LOADER_NAME=BOOTX64.EFI ;;
*)       echo "mkimage: unsupported ARCH ${ARCH}" >&2; exit 1 ;;
esac
LOADER="${LOADER:-${BUILD}/boot/${LOADER_NAME}}"
if [ -z "${NO_LOADER:-}" ] && { [ ! -f "${LOADER}" ] || [ ! -f "${BUILD}/boot/kernel" ]; }; then
	echo "mkimage: need ${LOADER} and ${BUILD}/boot/kernel for a UEFI image (bmake -C stand TARGET=${ARCH}; bmake kernel)" >&2
	# CI sets REQUIRE_LOADER=1 so a shipped image can never silently lack the loader.
	[ -n "${REQUIRE_LOADER:-}" ] && exit 1
	echo "mkimage: continuing without a UEFI loader (QEMU -kernel / U-Boot only image)" >&2
	NO_LOADER=1
fi
if [ -z "${NO_LOADER:-}" ]; then
	mmd -i "${IMG}@@1M" ::/EFI ::/EFI/BOOT
	mcopy -o -i "${IMG}@@1M" "${LOADER}" "::/EFI/BOOT/${LOADER_NAME}"
	mcopy -o -i "${IMG}@@1M" "${BUILD}/boot/kernel" ::/EFI/BOOT/kernel
	# Every kernel copy on the ESP must be byte-identical to the build output.
	_chk=$(mktemp "${TMPDIR:-/tmp}/ubixkchk.XXXXXX")
	mcopy -n -i "${IMG}@@1M" ::/EFI/BOOT/kernel "${_chk}"
	cmp -s "${_chk}" "${BUILD}/boot/kernel" || { rm -f "${_chk}"; echo "mkimage: ESP kernel copy differs from build" >&2; exit 1; }
	rm -f "${_chk}"
	echo "mkimage: ESP carries \\EFI\\BOOT\\${LOADER_NAME} + \\EFI\\BOOT\\kernel"
else
	echo "mkimage: NO_LOADER set; no UEFI loader on the ESP"
fi
if [ "${ARCH}" = "aarch64" ] && [ -f "${BUILD}/boot/kernel.img" ]; then
	mmd -i "${IMG}@@1M" ::/kernel 2>/dev/null || true
	mcopy -o -i "${IMG}@@1M" "${BUILD}/boot/kernel.img" ::/kernel/kernel
	echo "mkimage: FAT carries the flat arm64 Image at /kernel/kernel (U-Boot booti; /boot/kernel/kernel on-device)"
fi

# ── Build the root tree on the host, then lay it into the UbixFS pool ─────────
# STAGE mirrors the on-disk root layout exactly; `ubfs cpr` copies each top-level
# dir into the pool in one mount/commit cycle.  cpr skips symlinks, so the musl
# dynamic linker is installed as a real second copy (not a symlink).
STAGE=$(mktemp -d "${TMPDIR:-/tmp}/ubixstage.XXXXXX")
mkdir -p "${STAGE}"/bin "${STAGE}"/lib "${STAGE}"/sbin \
         "${STAGE}"/usr/bin "${STAGE}"/usr/sbin "${STAGE}"/usr/lib "${STAGE}"/usr/tests \
         "${STAGE}"/etc "${STAGE}"/etc/init.d "${STAGE}"/etc/dropbear \
         "${STAGE}"/var/log "${STAGE}"/var/tmp \
         "${STAGE}"/var/db/pkg "${STAGE}"/var/cache/pkg "${STAGE}"/var/lock \
         "${STAGE}"/tmp \
         "${STAGE}"/home/root "${STAGE}"/home/guest \
         "${STAGE}"/home/reddawg "${STAGE}"/home/bsd
# /tmp (and /var/tmp) are the world-writable scratch dirs tools expect — clang
# writes its intermediate .o there, and anything not honoring $TMPDIR defaults to
# /tmp.  Sticky + world-writable (1777) like a normal Unix.
chmod 1777 "${STAGE}/tmp" "${STAGE}/var/tmp" 2>/dev/null || true
# Home directories for the /etc/passwd users — a login shell (tcsh) chdirs to
# $HOME, so these must exist or the ssh session bails ("Failed chdir /home/...").
# sshd (dropbear) generates + persists its host key into /etc/dropbear on first
# connection (delay_hostkey); the dir must exist since dropbear won't mkdir it.

# libc.so IS musl's dynamic linker; install it under the DT_NEEDED soname and
# expose the INTERP path (/lib/ld-musl-${ARCH}.so.1) as a symlink to it.  cpr
# preserves the symlink into the pool, and the kernel's ubixfs resolver follows
# it (relative target, resolved against /lib) when loading the program interp.
cp "${BUILD}/lib/libc.so" "${STAGE}/lib/libc.so"
ln -s libc.so "${STAGE}/lib/ld-musl-${ARCH}.so.1"
for _l in libubix_api libpw libbearssl libz; do
	[ -f "${BUILD}/lib/${_l}.so" ] && cp "${BUILD}/lib/${_l}.so" "${STAGE}/lib/${_l}.so" || true
done

# Stage-0 link-time runtime so the on-device clang/ld.lld can LINK, not just
# compile.  The world link recipe (share/mk/ubix.musl.prog.mk) and clang's driver
# resolve these from /lib: the musl PIE startup/teardown objects (Scrt1.o, crti.o,
# crtn.o) and libgcc (-lgcc / --as-needed -lgcc_s).  libc.so is already staged
# above.  Without these, ld.lld errors "cannot open Scrt1.o" / "unable to find
# library -lgcc".  See docs/design/self-hosting-plan.md and the on-device link
# recipe (ld.lld currently still needs --threads=1, pending kernel pthread/futex).
_musllib="${BUILD}/obj/musl/lib"
for _o in Scrt1.o crti.o crtn.o; do
	if [ -f "${_musllib}/${_o}" ]; then
		cp "${_musllib}/${_o}" "${STAGE}/lib/${_o}"
	else
		echo "mkimage: warning: ${_musllib}/${_o} missing — on-device linking will fail" >&2
	fi
done
# crtbegin/crtend (lib/crtbegin): clang's driver adds them to every link that
# is not -nostdlib, so a bare on-device `clang hello.c` needs them in /lib.
for _o in crtbegin.o crtbeginS.o crtbeginT.o crtend.o crtendS.o; do
	if [ -f "${BUILD}/lib/${_o}" ]; then
		cp "${BUILD}/lib/${_o}" "${STAGE}/lib/${_o}"
	else
		echo "mkimage: warning: ${BUILD}/lib/${_o} missing — bare on-device clang links will fail" >&2
	fi
done
_libgcc=${LIBGCC:-$(${ARCH}-elf-gcc -print-libgcc-file-name 2>/dev/null || true)}
if [ -n "${_libgcc}" ] && [ -f "${_libgcc}" ]; then
	cp "${_libgcc}" "${STAGE}/lib/libgcc.a"
	cp "${_libgcc}" "${STAGE}/lib/libgcc_s.a" # satisfy ld's --as-needed -lgcc_s lookup
else
	echo "mkimage: warning: libgcc.a not found via ${ARCH}-elf-gcc — on-device linking will fail" >&2
fi

# On-device system headers so clang can compile real sources (#include <...>).
# (1) /usr/include = the musl header set assembled exactly as the world build's
#     -I path does: the main headers + a bits/ dir overlaid from arch/generic,
#     then arch/${ARCH} (arch wins), then the generated bits (alltypes.h/syscall.h).
# (2) /usr/lib/clang/18/include = clang's builtin resource headers (stddef.h,
#     stdarg.h, stdint.h, …).  The /usr-hierarchy copy loop below only stages the
#     TOP-LEVEL files of usr/lib, so the nested clang resource dir must be copied
#     explicitly here (this is why on-device clang reported it "nonexistent").
mkdir -p "${STAGE}/usr/include/bits"
cp -R contrib/musl/include/. "${STAGE}/usr/include/" 2>/dev/null || true
cp -R contrib/musl/arch/generic/bits/. "${STAGE}/usr/include/bits/" 2>/dev/null || true
cp -R "contrib/musl/arch/${ARCH}/bits/." "${STAGE}/usr/include/bits/" 2>/dev/null || true
cp -R "${BUILD}/obj/musl/obj/include/bits/." "${STAGE}/usr/include/bits/" 2>/dev/null || true
if [ -d "${BUILD}/usr/lib/clang/18/include" ]; then
	mkdir -p "${STAGE}/usr/lib/clang/18/include"
	cp -R "${BUILD}/usr/lib/clang/18/include/." "${STAGE}/usr/lib/clang/18/include/"
fi

# bmake's own system makefiles (sys.mk + bsd.*.mk) so on-device bmake has system
# rules — uBixOS's share/mk carries only custom ubix.*.mk, so without these bmake
# dies "no system rules (sys.mk)".  They ship with bmake's source in contrib/;
# world builds the bmake + sh (oksh) binaries themselves (bin/bmake, bin/sh), and
# the /bin copy loop below stages them.
if [ -d contrib/bmake-20240212/mk ]; then
	mkdir -p "${STAGE}/usr/share/mk"
	cp -R contrib/bmake-20240212/mk/. "${STAGE}/usr/share/mk/"
fi
# Desktop-only shared libraries: objGFX (compositor + every GUI app) and the
# NetSurf stack.  The base profile ships none of them.
if [ "${PROFILE}" = desktop ]; then
	for _l in libobjgfx libcss libdom libhubbub libparserutils libwapcaplet \
	          libnsfb libnsgif libnsbmp libnsutils libutf8proc libz libhttp; do
		[ -f "${BUILD}/lib/${_l}.so" ] && cp "${BUILD}/lib/${_l}.so" "${STAGE}/lib/${_l}.so" || true
	done
fi

# The whole world (all dynamically-linked PIE binaries).  Skip *.dbg sidecars
# (unstripped debug copies) and, for the base profile, the graphical apps.
for b in "${BUILD}"/bin/*; do
	case "${b}" in *.dbg) continue ;; esac
	[ -f "${b}" ] || continue
	_bn=$(basename "${b}")
	if [ "${PROFILE}" != desktop ]; then
		case "${DESKTOP_BINS}" in *" ${_bn} "*) continue ;; esac
	fi
	cp "${b}" "${STAGE}/bin/${_bn}"
done

# /usr-hierarchy: copy build/${ARCH}/{sbin,usr/bin,usr/sbin,usr/lib,usr/tests} verbatim.
for _sub in sbin usr/bin usr/sbin usr/lib usr/tests; do
	[ -d "${BUILD}/${_sub}" ] || continue
	for b in "${BUILD}/${_sub}"/*; do
		case "${b}" in *.dbg) continue ;; esac
		[ -f "${b}" ] || continue
		_bn=$(basename "${b}")
		# Honour the base profile: skip desktop-only binaries (views/vlogin/
		# settings now live in usr/sbin + usr/bin, so the same filter the /bin
		# loop applies must cover the /usr trees too).
		if [ "${PROFILE}" != desktop ]; then
			case "${DESKTOP_BINS}" in *" ${_bn} "*) continue ;; esac
		fi
		cp "${b}" "${STAGE}/${_sub}/${_bn}"
	done
done

# cc / c++ / clang++: clang picks C or C++ mode from argv[0], so these are just
# symlinks (cpr keeps symlinks, as for ld-musl above).  clang++.cfg is loaded by
# the driver in C++ mode whatever the name: it points C++ at the libc++ that
# tools/ports/llvm/bsd/stage-image.sh puts in /usr/lib/llvm-rt (the musl stubs
# satisfy the -lm the C++ driver adds; musl has libm inside libc).
if [ -f "${STAGE}/usr/bin/clang" ]; then
	for _alias in cc c++ clang++; do
		rm -f "${STAGE}/usr/bin/${_alias}"
		ln -s clang "${STAGE}/usr/bin/${_alias}"
	done
	# The toolchain is Apache-2.0 WITH LLVM-exception: ship its license with it.
	_llvm_lic=build/ports/llvm-18.1.8/LICENSE.TXT
	if [ -f "${_llvm_lic}" ]; then
		mkdir -p "${STAGE}/usr/share/licenses/llvm"
		cp "${_llvm_lic}" "${STAGE}/usr/share/licenses/llvm/LICENSE.TXT"
	else
		echo "mkimage: warning: ${_llvm_lic} missing — image ships clang without its license" >&2
	fi
	cat > "${STAGE}/usr/bin/clang++.cfg" <<'EOF'
-stdlib=libc++
-nostdinc++
-isystem /usr/lib/llvm-rt/include/c++/v1
-L/usr/lib/llvm-rt/lib
-L/usr/lib/llvm-rt/stub
-Wl,-lc++abi,-lunwind
EOF
fi

# System config files (etc/).  resolv.conf is the critical
# one (musl reads it for the nameserver); also csh.cshrc/csh.login, motd,
# termcap, fstab to parity with the i386 image.
for f in etc/*; do
	[ -f "$f" ] && cp "$f" "${STAGE}/etc/"
done
if [ -d etc/init.d ]; then
	for f in etc/init.d/*; do [ -f "$f" ] && cp "$f" "${STAGE}/etc/init.d/"; done
fi
# Package trust list: every etc/pkg/keys/*.pub is a public key `pkg` accepts
# signatures from (docs/design/packages-plan.md, Signing).  The directory
# always exists so the installed system has somewhere for a key to be added.
mkdir -p "${STAGE}/etc/pkg/keys"
for f in etc/pkg/keys/*.pub; do
	[ -f "$f" ] && cp "$f" "${STAGE}/etc/pkg/keys/" || true
done
# Credentials for login (root / user).  Staged last so tools/userdb (the build's
# canonical copy) wins over any etc/userdb.
[ -f tools/userdb ] && cp tools/userdb "${STAGE}/etc/userdb" || true

# Skeleton dotfiles.  Kept in the source tree as share/skel/dot.<name> (the "dot"
# prefix keeps them visible/greppable in the repo, BSD mtree convention) and
# installed as ~/.<name> into every home directory, plus /usr/share/skel for
# on-device account creation.  Without these a fresh login shell (tcsh) has no
# prompt/history config and the home dirs would be empty.
if [ -d share/skel ]; then
	mkdir -p "${STAGE}/usr/share/skel"
	for _sk in share/skel/dot.*; do
		[ -f "$_sk" ] || continue
		_base=$(basename "$_sk")        # e.g. dot.tcshrc
		_dot=".${_base#dot.}"           # e.g. .tcshrc
		cp "$_sk" "${STAGE}/usr/share/skel/${_base}"
		for _hd in "${STAGE}"/home/*/; do
			[ -d "$_hd" ] && cp "$_sk" "${_hd}${_dot}"
		done
	done
	echo "mkimage: installed skel dotfiles into /home/* and /usr/share/skel"
fi

# App icons.  The taskbar's Start grid loads /usr/share/icons/<exec-basename>.png
# per app (via objGFX ogImage), falling back to a hand-drawn glyph when absent —
# so the dir may be empty for now.  Stage any PNGs kept in the source tree at
# share/icons/.  (A self-contained ELF-embedded alternative is designed in
# docs/design/app-icon-embedding-plan.md.)
mkdir -p "${STAGE}/usr/share/icons"
if [ -d share/icons ]; then
	for _ic in share/icons/*.png; do
		[ -f "$_ic" ] && cp "$_ic" "${STAGE}/usr/share/icons/"
	done
	# ubixos-v2 UI icon set, rendered from share/icons/src by tools/mkicons.sh
	# into one directory per pixel size (16 / 24 / 48).
	for _d in share/icons/*/; do
		_s=$(basename "$_d")
		[ "$_s" = src ] && continue
		mkdir -p "${STAGE}/usr/share/icons/$_s"
		cp "$_d"*.png "${STAGE}/usr/share/icons/$_s/" 2>/dev/null || true
	done
	echo "mkimage: installed app icons into /usr/share/icons"
fi

# --- desktop-profile assets (the base profile ships none of these) ----------
if [ "${PROFILE}" = desktop ]; then
	mkdir -p "${STAGE}"/var/fonts "${STAGE}"/var/background "${STAGE}"/var/db \
	         "${STAGE}"/usr/local/share/netsurf

	# DOOM IWAD — vdoom defaults to /bin/doom1.wad.  Search tools/ then ~/Downloads.
	_doom_wad=""
	for _candidate in "tools/doom1.wad" "$HOME/Downloads/doom1.wad"; do
		[ -f "$_candidate" ] && { _doom_wad="$_candidate"; break; }
	done
	if [ -n "$_doom_wad" ]; then
		cp "$_doom_wad" "${STAGE}/bin/doom1.wad"
		echo "mkimage: installed DOOM IWAD: $_doom_wad -> /bin/doom1.wad"
	else
		echo "mkimage: doom1.wad not found (tools/ or ~/Downloads) — vdoom will be a black window"
	fi

	# TrueType fonts for objGFX's scalable-font backend + desktop wallpapers.
	for f in tools/*.ttf; do [ -f "$f" ] && cp "$f" "${STAGE}/var/fonts/"; done
	for f in tools/backgrounds/*.bmp tools/backgrounds/*.png; do
		[ -f "$f" ] && cp "$f" "${STAGE}/var/background/"
	done

	# ubistry registry seed.  Regenerate from its single source of truth
	# (tools/makereg.c); tools/ubistry.db is a build artifact (not tracked).
	_makereg="$(mktemp "${TMPDIR:-/tmp}/ubxmakereg.XXXXXX")" && cc -o "$_makereg" tools/makereg.c \
		&& ( cd tools && "$_makereg" >/dev/null ) && rm -f "$_makereg"
	[ -f tools/ubistry.db ] && cp tools/ubistry.db "${STAGE}/var/db/ubistry.db" || true

	# NetSurf browser runtime resources + the stb_truetype faces (8.3 names so the
	# FAT driver never disambiguates colliding long-name aliases).
	if [ -d contrib/netsurf-res ]; then
		cp -R contrib/netsurf-res/. "${STAGE}/usr/local/share/netsurf/"
		install_face() { [ -f "tools/$1" ] && cp "tools/$1" "${STAGE}/usr/local/share/netsurf/$2"; }
		install_face DejaVuSans.ttf                 SANS.TTF
		install_face DejaVuSans-Bold.ttf            SANSB.TTF
		install_face DejaVuSans-Oblique.ttf         SANSI.TTF
		install_face DejaVuSans-BoldOblique.ttf     SANSBI.TTF
		install_face DejaVuSerif.ttf                SERIF.TTF
		install_face DejaVuSerif-Bold.ttf           SERIFB.TTF
		install_face DejaVuSerif-Italic.ttf         SERIFI.TTF
		install_face DejaVuSerif-BoldItalic.ttf     SERIFBI.TTF
		install_face DejaVuSansMono.ttf             MONO.TTF
		install_face DejaVuSansMono-Bold.ttf        MONOB.TTF
		install_face DejaVuSansMono-Oblique.ttf     MONOI.TTF
		install_face DejaVuSansMono-BoldOblique.ttf MONOBI.TTF
		echo "mkimage: staged NetSurf resources (/usr/local/share/netsurf)"
	fi
fi # end desktop-profile assets

# ── UbixFS pool ROOT (plan K5/M4): build the pool directly from STAGE and write
#    it into the raw pool partition (type 0x9C).  The kernel mounts this as / via
#    the virtio-blk MBR partition device + the bcache raw vdev — the same path
#    proven on i386.  The host `ubfs` is the same portable core. ───────────────
if ( cd tools/ubixfs && bmake ubfs ) && [ -x tools/ubixfs/ubfs ]; then
	UBFS=tools/ubixfs/ubfs
	# Author the pool DIRECTLY inside its partition via ubfs's '@<offset>' suffix —
	# no temp pool file, no multi-GB dd splice.  ubfs writes only the real metadata
	# + file blocks at byte (POOL_LBA × 512); the rest of the partition stays a hole,
	# so the image stays sparse and the build moves megabytes, not gigabytes.
	POOL_OFF=$(( POOL_LBA * 512 ))
	echo "mkimage: building UbixFS pool root (${POOL_FS_MB} MB) in place at LBA ${POOL_LBA} (byte ${POOL_OFF})"
	"${UBFS}" mkpool "${IMG}@${POOL_OFF}" "${POOL_FS_MB}M" >/dev/null
	for _d in "${STAGE}"/*; do
		[ -d "${_d}" ] || continue
		if ! "${UBFS}" cpr "${_d}" "${IMG}@${POOL_OFF}:/$(basename "${_d}")" >/dev/null; then
			echo "mkimage: ERROR — ubfs cpr of ${_d} failed" >&2
			rm -rf "${STAGE}"
			exit 1
		fi
	done
	# Guarantee the world-writable scratch dirs exist even though they are empty
	# (cpr of an empty staging dir may no-op) — clang writes its intermediate .o to
	# /tmp (or $TMPDIR), and tools that ignore $TMPDIR default to /tmp.
	"${UBFS}" mkdir "${IMG}@${POOL_OFF}" /tmp >/dev/null 2>&1 || true
	"${UBFS}" mkdir "${IMG}@${POOL_OFF}" /var/tmp >/dev/null 2>&1 || true
	# Backing directories for the kernel/automountd mount points.  A mount is a VFS
	# overlay resolved by longest-prefix match, so it correctly shadows an empty
	# backing dir when accessed (ls /dev shows devfs, not the empty dir) — but `ls /`
	# reads the pool's on-disk entries, so without these real dirs the mount points
	# do not appear in the root listing at all.  Create them (the Unix model: a
	# mount point is always a real directory) so /boot, /dev, /proc, /mnt, /ram show.
	for _mp in boot dev proc mnt ram; do
		"${UBFS}" mkdir "${IMG}@${POOL_OFF}" "/${_mp}" >/dev/null 2>&1 || true
	done
	_mib=$(du -m "${STAGE}" 2>/dev/null | tail -1 | cut -f1)
	echo "mkimage: installed pool root (~${_mib} MiB) -> UbixFS pool / (LBA ${POOL_LBA})"
	echo "mkimage: done — pool /bin contents:"
	"${UBFS}" ls "${IMG}@${POOL_OFF}" /bin 2>/dev/null | head -20
else
	echo "mkimage: ERROR — host ubfs tool unavailable; pool root not built" >&2
	rm -rf "${STAGE}"
	exit 1
fi

rm -rf "${STAGE}"
echo "  (boot with: bmake run-debug-aarch64 TARGET=aarch64)"
