#!/bin/bash
set -e
B=/Volumes/SSD/Codex-K30Pro-iOS26/work/wifi-build
W=$B/lx
XNU_SRC=/Volumes/SSD/Users/luuu/Documents/Codex/2026-12-09/ban/work/star-ios26-port
LD=/Volumes/SSD/Codex-K30Pro-iOS26/xnu-deps/host/bin/ld64
NM="xcrun nm"
SIZE="xcrun size"

VERSION=7.0.14
FREEBSD=15.1
ATH=drivers/net/wireless/ath

cd "$B"

if [ ! -d src/ath11k ]; then
	echo "=== Unpacking Linux $VERSION ath11k ==="
	rm -rf src unpacked
	mkdir unpacked
	tar xJf linux-$VERSION.tar.xz -C unpacked --strip-components=1 \
		linux-$VERSION/$ATH/ath11k linux-$VERSION/$ATH/spectral_common.h
	mkdir src
	mv unpacked/$ATH/ath11k src/ath11k
	mv unpacked/$ATH/spectral_common.h src/
	rm -rf unpacked
fi

FSYS="compat/linuxkpi sys arm64/include net net80211 netinet netinet6 vm kern tools libkern ddb
	security fs/pseudofs crypto opencrypto geom bsm isa cam rpc xdr x86/include ofed/include
	dev/pci dev/ofw dev/fdt dev/acpica dev/usb dev/iicbus dev/backlight
	contrib/ck/include contrib/dev/acpica/include contrib/libnv"

if [ ! -d freebsd/sys ]; then
	echo "=== Unpacking FreeBSD $FREEBSD LinuxKPI headers ==="
	rm -rf freebsd gen obj
	mkdir freebsd
	tar xJf freebsd-$FREEBSD-src.txz -C freebsd --strip-components=2 usr/src/COPYRIGHT \
		$(for d in $FSYS; do echo usr/src/sys/$d; done)
	for p in "$W"/patches/*.patch; do
		[ -f "$p" ] && patch -s --no-backup-if-mismatch -d freebsd -p1 < "$p"
	done
fi
S=$B/freebsd/sys

if [ ! -d gen ]; then
	echo "=== Generating FreeBSD interface headers ==="
	mkdir gen
	(
		cd gen
		ln -s "$S/arm64/include" machine
		for m in kern/device_if.m kern/bus_if.m dev/pci/pci_if.m dev/pci/pci_iov_if.m dev/pci/pcib_if.m \
			dev/iicbus/iicbus_if.m dev/iicbus/iicbb_if.m dev/backlight/backlight_if.m dev/usb/usb_if.m \
			dev/ofw/ofw_bus_if.m; do
			awk -f "$S/tools/makeobjops.awk" "$S/$m" -h
		done
		for o in h p q; do awk -f "$S/tools/vnode_if.awk" "$S/kern/vnode_if.src" -$o; done
		for o in $(grep -rhoE "opt_[a-z0-9_]+\.h" "$S" | sort -u) lkpi_iic_if.h; do : > "$o"; done
		printf '#define INET 1\n#define INET6 1\n' > opt_inet.h
		printf '#define INET6 1\n' > opt_inet6.h
		printf '#define SMP 1\n' > opt_global.h
	)
fi

DRIVER="core hal qmi ce hw fw htc wmi mac reg peer dp dp_rx dp_tx hal_rx hal_tx dbring p2p"
CC="xcrun clang -target arm64-apple-ios16.5"
CFLAGS="-mkernel -mgeneral-regs-only -fno-builtin -fno-common -ffreestanding -fno-strict-aliasing
	-funsigned-char -nostdinc -std=gnu17 -O2 -g -w
	-D__FreeBSD__=15 -D_KERNEL -DKLD_MODULE -DHAVE_KERNEL_OPTION_HEADERS -include opt_global.h
	-I$W/include -Igen -I$S -I$S/contrib/ck/include
	-I$S/compat/linuxkpi/common/include -I$S/compat/linuxkpi/dummy/include
	-include $S/compat/linuxkpi/common/include/linux/kconfig.h -DLINUXKPI_VERSION=70000
	-DLX_POOL_MB=64u -DLX_RINGS_MB=24u"
DFLAGS="-Isrc/ath11k -Isrc -include $W/include/lx_prelude.h -DCONFIG_ATH11K_AHB -DCONFIG_ATH11K_DEBUG
	-DKBUILD_MODNAME=\"ath11k\"
	-DLX_REDWOOD_LX_H=\"$XNU_SRC/bsd/sys/redwood_lx.h\"
	-DLX_REDWOOD_QMI_H=\"$XNU_SRC/bsd/sys/redwood_qmi.h\""

mkdir -p obj out
rm -f obj/*.err

echo "=== Compiling ath11k + wifi/lx ==="
compile() {
	local src=$1 obj=$2
	shift 2
	$CC $CFLAGS "$@" -c "$src" -o "$obj" 2> "$obj.err" || rm -f "$obj"
}
for f in $DRIVER; do compile "src/ath11k/$f.c" "obj/ath11k_$f.o" $DFLAGS & done
for f in "$W"/src/*.c; do [ -f "$f" ] && compile "$f" "obj/lx_$(basename "$f" .c).o" $DFLAGS "-I$W/src" & done
wait

bad=
for f in obj/*.err; do
	if [ -s "$f" ] && [ ! -f "${f%.err}" ]; then
		echo "--- $(basename "$f" .o.err)"
		grep -m6 -A3 "error:" "$f"
		bad=1
	fi
done
[ -z "$bad" ] || exit 1

OBJECTS=$(for f in $DRIVER; do echo "obj/ath11k_$f.o"; done; for f in "$W"/src/*.c; do echo "obj/lx_$(basename "$f" .c).o"; done)
KERNEL="memcmp memcpy memmove memset strcmp strncmp strlen strchr strrchr strlcpy strlcat bzero
	snprintf vsnprintf __stack_chk_fail __stack_chk_guard"

$LD -r -arch arm64 $OBJECTS -o out/all.o 2> out/ld.err || { cat out/ld.err; exit 1; }
$NM -u -j out/all.o | sed 's/^_//' | sort -u > out/undefined.txt
: > out/stubs.txt
: > out/stubs.s
missing=
for s in $(cat out/undefined.txt); do
	case " $(echo $KERNEL) " in *" $s "*) continue ;; esac
	case $s in
	lx_os_*|qmi_*|redwood_qmi_*|section\$*) continue ;;
	ath11k_*|__ath11k_*) ;;
	*) echo "build-ath11k-lmi.sh: nothing defines $s" >&2; missing=1; continue ;;
	esac
	echo "$s" >> out/stubs.txt
	printf '\t.globl _%s\n_%s:\n\tadrp x0, 1f@PAGE\n\tadd x0, x0, 1f@PAGEOFF\n\tb _lx_stub\n\t.cstring\n1:\t.asciz "%s"\n\t.text\n\t.p2align 2\n' \
		"$s" "$s" "$s" >> out/stubs.s
done
[ -z "$missing" ] || exit 1

$CC -c out/stubs.s -o out/stubs.o
printf '_lx_prepare\n_lx_start\n_lx_stop\n_lx_transmit\n' > out/exported.txt
$LD -r -arch arm64 -exported_symbols_list out/exported.txt out/all.o out/stubs.o -o out/ath11k.o 2> out/ld.err || { cat out/ld.err; exit 1; }
rm -f out/all.o
echo "=== SUCCESS: $B/out/ath11k.o ==="
ls -lh out/ath11k.o
echo "Undefined symbols required from kernel:"
$NM -u -j out/ath11k.o | grep -v 'section\$' | sort
