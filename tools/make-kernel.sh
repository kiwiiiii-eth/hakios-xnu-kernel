#!/bin/bash
# tools/make-kernel.sh [make args]: build the kernel, and judge the result by what failed, not by the exit status.
#
#   tools/make-kernel.sh -j8         what `make kernel` runs
#   tools/make-kernel.sh --judge LOG   judge a log of an earlier build (no build; this is how it is tested)
#
# xnu-build.sh has to be run with -k ("keep going"), and with it the build exits 2 on this configuration
# even though the kernel is linked: the last steps of XNU's own build make the kernel extensions' symbol
# sets (config/*.symbolset) and run check_all_exports, and they fail with "exported name not in import
# list" for names this kernel does not have (DriverKit's IOService methods, Apple silicon's _t8110dart_*):
# the machine configuration for an Android phone leaves those parts out. Nothing here loads a kext. But
# an exit status that is always 2 says nothing, and ignoring it would let a real compile or link error
# pass. So this accepts exactly the failures that belong to those symbol-set steps, and any other make
# target that fails (a compile, a link) fails the build. Then the kernel file must exist.
cd "$(dirname "$0")/.." || exit 1
KERNEL=${KERNEL:-xnu-src/xnu-8796.121.2/BUILD/obj/DEVELOPMENT_ARM64_BCM2837/mach.development.bcm2837}

# the make targets that failed, less the ones that are the symbol-set steps and the targets that only
# stand above them (config_all and the recursion into config/, and the top-level `all`). GNU make 4 names the makefile's line
# in a failed target ([Makefile:12: all]); macOS's make 3.81 does not ([all]).
unexpected_failures() {
	grep -E '^make(\[[0-9]+\])?: \*\*\* ' "$1" |
		grep -vE '\.symbolset\]|check_all_exports|config_all|_recurse_into_config|\[(Makefile:[0-9]+: )?all\] Error'
}

judge() { # judge LOG: 0 if the kernel is built and only the symbol-set steps failed
	local bad
	bad=$(unexpected_failures "$1")
	if [ -n "$bad" ]; then
		echo "make-kernel: a build step failed that is not one of the kext symbol-set checks:"
		echo "$bad" | cut -c1-200
		return 1
	fi
	[ -f "$KERNEL" ] || { echo "make-kernel: no kernel was produced: $KERNEL"; return 1; }
	return 0
}

if [ "$1" = --judge ]; then
	judge "$2" && echo "make-kernel: the log shows a built kernel; only the kext symbol-set checks failed"
	exit
fi

# what was edited in drivers/ goes into the kernel tree first (only what is newer than the tree's copy), and then the
# drivers the .config builds (CONFIG_HAKIOS_*; every driver when there is no .config): docs/drivers-config.md
if [ -d xnu-src/xnu-8796.121.2 ]; then
	xnu/sync-drivers.sh xnu-src/xnu-8796.121.2 || exit 1
	python3 tools/hakios-config.py kernel --tree xnu-src/xnu-8796.121.2 || exit 1
	# Every hunk of xnu/hakios.patch is in the tree: xnu/apply.sh applies it once, when it makes the tree, so a hunk added
	# to the patch since (in another tree, then merged) is missing here and the kernel builds without it -- the kernels of
	# Beta 0.8.5 and 0.8.6 had no root_ufs (iokit/bsddev/IOKitBSDInit.cpp) and an install off the flash did not start.
	# The two conf/files lists are made again by hakios-config.py. XNU_PATCH_CHECK=0 while a change in the tree is not
	# exported yet (xnu/export.sh).
	if [ "${XNU_PATCH_CHECK:-1}" != 0 ] &&
	    ! git -C xnu-src/xnu-8796.121.2 apply -R --check --exclude=bsd/conf/files --exclude=iokit/conf/files ../../xnu/hakios.patch; then
		echo "make-kernel: xnu-src/xnu-8796.121.2 lacks part of xnu/hakios.patch (above): apply it there, or XNU_PATCH_CHECK=0" >&2
		exit 1
	fi
fi
# The WCN3990's message descriptions (tools/mk-wlfw10.sh) are a header in the build directory, where git does not keep
# it: a tree made again by xnu/apply.sh has none, and without it mpss845's step 11 compiles to a line that says so -- a
# kernel with no Wi-Fi, and with it no cellular data, that built without a word (29 November). With mpss845 in the
# kernel the build stops instead (ALLOW_NO_WLFW=1 builds it all the same); and once the header is there and newer than
# mpss845's object, that object is made again, since make took the header for no input of it when it was missing.
if [ ! -f .config ] || grep -q '^CONFIG_HAKIOS_MPSS845=y' .config; then
	wlfw=$(dirname "$KERNEL")/bsd/DEVELOPMENT/hakios.wlfw_ath10k.h
	if [ ! -f "$wlfw" ] && [ -z "${ALLOW_NO_WLFW:-}" ]; then
		# (mk-wlfw10.sh writes it into the build directory, which a first build has not made yet)
		echo "make-kernel: no hakios.wlfw_ath10k.h in the build directory: tools/mk-wlfw10.sh makes it"
		mkdir -p "$(dirname "$wlfw")"
		if ! tools/mk-wlfw10.sh || [ ! -f "$wlfw" ]; then
			echo "make-kernel: tools/mk-wlfw10.sh did not make $wlfw: without it this kernel has no Wi-Fi (ALLOW_NO_WLFW=1 builds it anyway)" >&2
			exit 1
		fi
	fi
	if [ -f "$wlfw" ] && [ -f "$(dirname "$wlfw")/hakios.mpss845.o" ] && [ "$wlfw" -nt "$(dirname "$wlfw")/hakios.mpss845.o" ]; then
		touch xnu-src/xnu-8796.121.2/bsd/dev/hakios.mpss845.c
		echo "make-kernel: hakios.wlfw_ath10k.h is newer than mpss845's object: mpss845 is compiled again"
	fi
fi
# ath10k (the WCN3990's driver, through lx) is linked in from xnu-deps/build/ath10k/out/ath10k.o, which tools/mk-ath10k.sh
# makes and make does not: a change to wifi/lx made after it would leave the kernel with the old driver, silently (the
# TKIP fix, 29 November). With WIFI10 in the kernel, an object older than wifi/lx stops the build.
if [ ! -f .config ] || grep -q '^CONFIG_HAKIOS_WIFI10=y' .config; then
	ath10k=xnu-deps/build/ath10k/out/ath10k.o
	if [ -f "$ath10k" ] && [ -z "${ALLOW_OLD_ATH10K:-}" ] &&
	    newer=$(find wifi/lx -type f \( -name '*.c' -o -name '*.h' -o -name '*.patch' \) -newer "$ath10k" 2>/dev/null | head -3) &&
	    [ -n "$newer" ]; then
		echo "make-kernel: wifi/lx is newer than $ath10k ($(echo $newer)): run tools/mk-ath10k.sh first, with GNU sha256sum and" \
		    "the hostbin's llvm-nm and llvm-size on PATH (ALLOW_OLD_ATH10K=1 builds with the old one anyway)" >&2
		exit 1
	fi
fi
log=${KERNEL_LOG:-xnu-build.log}
./xnu-build.sh -k "$@" 2>&1 | tee "$log"
status=${PIPESTATUS[0]}
# The kernel's name is HakiOS's: XNU's build calls its output mach.<config>.<machine>, and the copy every tool takes
# (xl, make phone, make qemu-open, tools/update-prebuilt.sh) is ./hakios-kernel
named() { cp -p "$KERNEL" hakios-kernel && echo "make-kernel: built: hakios-kernel ($KERNEL)"; }
if [ "$status" -eq 0 ]; then
	named
	exit 0
fi
if judge "$log"; then
	named
	echo "make-kernel: (exit status $status is the kext symbol-set checks failing, as they do on this configuration; see $0)"
	exit 0
fi
exit 1
