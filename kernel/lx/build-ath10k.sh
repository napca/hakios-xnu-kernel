#!/bin/bash
set -euo pipefail
shopt -s nullglob
ROOT=$(cd "$(dirname "$(readlink -f "$0")")/../.." && pwd)
# shellcheck source=../env.sh
source "$ROOT/kernel/env.sh"
LINUX_SRC=${LINUX_SRC:-/tmp/sdm845-linux}
B=$XNUDEPS/build/ath10k
W=$ROOT/kernel/lx
ATH=drivers/net/wireless/ath
COMMON="ath.h regd.h regd_common.h regd.c dfs_pattern_detector.h"
mkdir -p "$B"
cd "$B"

if [ ! -d src/ath10k ]; then
	[ -d "$LINUX_SRC/$ATH/ath10k" ] || { echo "build-ath10k.sh: missing $LINUX_SRC/$ATH/ath10k" >&2; exit 1; }
	rm -rf src
	mkdir -p src
	cp -a "$LINUX_SRC/$ATH/ath10k" src/ath10k
	cp -a "$LINUX_SRC/$ATH/spectral_common.h" src/
	for h in $COMMON; do cp -a "$LINUX_SRC/$ATH/$h" src/; done
fi

FREEBSD=15.1
FREEBSD_SHA256=cf5762da53fd52e1eaf0f9ceee9bf58cbe314c821031d0d9ffa76823185a89e1
FSYS="compat/linuxkpi sys arm64/include net net80211 netinet netinet6 vm kern tools libkern ddb
	security fs/pseudofs crypto opencrypto geom bsm isa cam rpc xdr x86/include ofed/include
	dev/pci dev/ofw dev/fdt dev/acpica dev/usb dev/iicbus dev/backlight
	contrib/ck/include contrib/dev/acpica/include contrib/libnv"
PATCHES=$(cat "$W"/patches/*.patch 2>/dev/null | sha256sum | cut -d' ' -f1)
if [ "$(cat freebsd/.release 2>/dev/null)" != "$FREEBSD $FREEBSD_SHA256 $PATCHES" ]; then
	echo "$FREEBSD_SHA256  freebsd-$FREEBSD-src.txz" | sha256sum -c --quiet
	rm -rf freebsd gen obj
	mkdir freebsd
	tar xJf freebsd-$FREEBSD-src.txz -C freebsd --strip-components=2 usr/src/COPYRIGHT \
		$(for d in $FSYS; do echo usr/src/sys/$d; done)
	for p in "$W"/patches/*.patch; do
		[ -f "$p" ] && patch -s --no-backup-if-mismatch -d freebsd -p1 < "$p"
	done
	echo "$FREEBSD $FREEBSD_SHA256 $PATCHES" > freebsd/.release
fi
S=$B/freebsd/sys

if [ ! -f gen/.complete ]; then
	rm -rf gen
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
		touch .complete
	)
fi

DRIVER="core ce htc htt htt_rx htt_tx hw mac txrx wmi wmi-tlv snoc p2p"
export IPHONEOS_DEPLOYMENT_TARGET=16.5
CC="clang -target arm64-apple-darwin"
LD=$XNUDEPS/host/bin/ld64
if [ "${TOOLCHAIN:-}" = cctools ]; then
	# The last XNU build may have left the LLVM wrapper in host/bin.
	LD=$THEOS/toolchain/linux/iphone/bin/ld
fi
CFLAGS="-mkernel -mgeneral-regs-only -fno-builtin -fno-common -ffreestanding -fno-strict-aliasing
	-funsigned-char -nostdinc -std=gnu17 -O2 -g -w
	-D__FreeBSD__=15 -D_KERNEL -DKLD_MODULE -DHAVE_KERNEL_OPTION_HEADERS -include opt_global.h
	-I$W/include-ath10k -I$W/include -isystem gen -isystem $S -isystem $S/contrib/ck/include
	-isystem $S/compat/linuxkpi/common/include -isystem $S/compat/linuxkpi/dummy/include
	-include $S/compat/linuxkpi/common/include/linux/kconfig.h -DLINUXKPI_VERSION=70000"
DFLAGS="-isystem src/ath10k -isystem src -include $W/include-ath10k/lx_ath10k_prelude.h -DCONFIG_ATH10K_SNOC -DCONFIG_ATH10K_DEBUG
	-DKBUILD_MODNAME=\"ath10k\""
for h in lx qmi; do
	[ -f "$XNU_SRC/bsd/sys/board/$h.h" ] || { echo "build-ath10k.sh: missing bsd/sys/board/$h.h" >&2; exit 1; }
done
DFLAGS="$DFLAGS -DLX_HAKIOS_LX_H=\"$XNU_SRC/bsd/sys/board/lx.h\" -DLX_HAKIOS_QMI_H=\"$XNU_SRC/bsd/sys/board/qmi.h\""
mkdir -p obj out
rm -f obj/*.err out/ath10k.o

compile() {
	local src=$1 obj=$2
	shift 2
	# A prior .d can still name an unpatched input. Check the current
	# source and the absolute script path too (we have changed directory).
	if [ -f "$obj" ] && [ -f "$obj.d" ] && [ "$obj" -nt "$src" ] && [ "$obj" -nt "$W/build-ath10k.sh" ] &&
	    grep -Fq " $src " "$obj.d" &&
	    [ -z "$(find $(sed -e 's/^[^:]*://' -e 's/\\$//' "$obj.d") -newer "$obj" 2>/dev/null | head -1 || true)" ]; then
		return
	fi
	$CC $CFLAGS "$@" -MMD -MF "$obj.d" -c "$src" -o "$obj" 2> "$obj.err" || rm -f "$obj"
}

# Keep the import pristine. Recreate the SNOC adaptations from it each time.
ADAPTED="ce htt_rx htt_tx mac snoc txrx wmi-tlv"
for f in $ADAPTED; do
	patch -s -f -F 0 -o "gen/$f.c" "src/ath10k/$f.c" < "$W/ath10k-patches/$f.c.patch"
done
compile src/regd.c obj/ath_regd.o $DFLAGS &
for f in $DRIVER; do
	case " $ADAPTED " in
	*" $f "*) compile "gen/$f.c" "obj/ath10k_$f.o" $DFLAGS -iquote src/ath10k & ;;
	*) compile "src/ath10k/$f.c" "obj/ath10k_$f.o" $DFLAGS & ;;
	esac
done
LXSOURCES="$W/src/lx_base.c $W/src/lx_80211.c $W/src/lx_wpa.c $(echo "$W"/src-ath10k/*.c)"
for f in $LXSOURCES; do
	compile "$f" "obj/lx_$(basename "$f" .c).o" $DFLAGS -I"$W/src" &
done
wait

bad=
for f in obj/*.err; do
	if [ ! -f "${f%.err}" ]; then
		echo "--- $(basename "$f" .o.err)"
		cat "$f"
		bad=1
	fi
done
[ -z "$bad" ] || exit 1

OBJECTS=$(echo obj/ath_regd.o; for f in $DRIVER; do echo "obj/ath10k_$f.o"; done; for f in $LXSOURCES; do echo "obj/lx_$(basename "$f" .c).o"; done)
KERNEL="memcmp memcpy memmove memset strcmp strncmp strlen strchr strrchr strlcpy strlcat bzero
	snprintf vsnprintf __stack_chk_fail __stack_chk_guard"
$LD -r -arch arm64 $OBJECTS -o out/all.o 2> out/ld.err || { cat out/ld.err; exit 1; }
llvm-nm -u --format=just-symbols out/all.o | sed 's/^_//' | sort > out/undefined.txt
LX_GAPS="linuxkpi_cfg80211_calculate_bitrate linuxkpi_ieee80211_get_tid
 linuxkpi_ieee80211_next_txq linuxkpi_ieee80211_schedule_txq linuxkpi_ieee80211_stop_queue
 linuxkpi_ieee80211_tx_dequeue linuxkpi_ieee80211_txq_schedule_start linuxkpi_ieee80211_wake_queue
 linuxkpi_skb_copy lkpi_get_linuxkpi_ieee80211_regdomain"
: > out/lx-gaps.txt
: > out/stubs.txt
: > out/stubs.s
missing=
for s in $(cat out/undefined.txt); do
	case " $(echo $KERNEL) " in *" $s "*) continue ;; esac
	case $s in
	lx_os_*|section\$*) continue ;;
	ath10k_*|__ath10k_*) ;;
	*) case " $(echo $LX_GAPS) " in
	   *" $s "*) echo "$s" >> out/lx-gaps.txt ;;
	   *) echo "build-ath10k.sh: nothing defines $s" >&2; missing=1; continue ;;
	   esac ;;
	esac
	echo "$s" >> out/stubs.txt
	printf '\t.globl _%s\n_%s:\n\tadrp x0, 1f@PAGE\n\tadd x0, x0, 1f@PAGEOFF\n\tb _lx_stub\n\t.cstring\n1:\t.asciz "%s"\n\t.text\n\t.p2align 2\n' \
		"$s" "$s" "$s" >> out/stubs.s
done
[ -z "$missing" ] || exit 1
$CC -c out/stubs.s -o out/stubs.o
printf '_lx_backend_id\n_lx_prepare\n_lx_start\n_lx_stop\n_lx_transmit\n' > out/exported.txt
$LD -r -arch arm64 -exported_symbols_list out/exported.txt out/all.o out/stubs.o -o out/ath10k.o 2> out/ld.err ||
	{ cat out/ld.err; exit 1; }
rm -f out/all.o
echo "build-ath10k.sh: out/ath10k.o built cleanly!"
