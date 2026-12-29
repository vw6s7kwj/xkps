#!/bin/sh
# Builds the PS4 package with the OpenOrbis toolchain (Ubuntu / WSL).
#   cd ~/PS4-Download-Manager && sh tools/build-ps4.sh
# Needs $OO_PS4_TOOLCHAIN, clang, lld, python3, and the project folder $OO_PS4_TOOLCHAIN/samples/ps4dm
# (the hello_world sample renamed, with the Makefile's TITLE / TITLE_ID / CONTENT_ID set).
set -e
[ -n "${OO_PS4_TOOLCHAIN:-}" ] || { echo "OO_PS4_TOOLCHAIN is not set"; exit 1; }
HERE=$(cd "$(dirname "$0")/.." && pwd)
cd "$HERE"
PROJ="$OO_PS4_TOOLCHAIN/samples/ps4dm"
[ -f "$PROJ/Makefile" ] || { echo "project folder not found: $PROJ"; exit 1; }
# Always start from the pristine Makefile (saved the first time any of this ever touched it) and
# re-apply only the libraries this run of the script actually wants: a library a past run linked in
# but this one does not must not linger, since the Makefile lives outside this project's own zip and
# nothing else here ever cleans it back up.
[ -f "$PROJ/Makefile.orig" ] && cp "$PROJ/Makefile.orig" "$PROJ/Makefile"
# The pkg's APP_VER follows this build (0.16.31 -> "16.31"): it was always "1.00", so the PS4 saw every build as
# the same version and GoldHEN's Package Installer said "already installed" until the app was deleted first
# (16/12). MINOR.PATCH keeps growing as long as PATCH stays under 100.
PSDM_SFO_VER=$(sed -n 's/.*PSDM_VERSION *"0\.\([0-9]*\)\.\([0-9]*\)".*/\1 \2/p' "$HERE/src/version.h" | head -n 1 | awk '{ if ($2 < 100 && $1 < 100) printf "%02d.%02d", $1, $2 }')
# 0.16.43: PS4DM_TEST=1 builds the THROWAWAY test app for the update notice: another title id (BREW09999), another
# name ("PS4DM Teste") and the version in PS4DM_TEST_VERSION (0.0.1, 0.0.2...). It can be installed, updated and
# deleted without ever touching the real app (BREW00084) -- installing over the real one corrupted it before.
#   PS4DM_TEST=1 PS4DM_TEST_VERSION=0.0.1 sh tools/build-ps4.sh
TEST_FLAGS=""
if [ "${PS4DM_TEST:-}" = "1" ]; then
    TV=${PS4DM_TEST_VERSION:-0.0.1}
    sed -i "s/^TITLE *:= .*/TITLE       := PS4DM Teste/; s/^TITLE_ID *:= .*/TITLE_ID    := BREW09999/; s/^CONTENT_ID *:= .*/CONTENT_ID  := IV0000-BREW09999_00-PS4DMUPDTEST0000/" "$PROJ/Makefile"
    PSDM_SFO_VER=$(echo "$TV" | awk -F. '{ printf "%02d.%02d", $2, $3 }')
    TEST_FLAGS="-DPSDM_TITLE_ID=\\\"BREW09999\\\" -DPSDM_VERSION=\\\"$TV\\\""
    echo "THROWAWAY TEST APP: PS4DM Teste, BREW09999, version $TV"
else
    # 0.16.50: the real app always gets its own name and title id back. A test build left them in the project
    # Makefile, and the next normal build would have made a "PS4DM Teste" pkg with the real version number.
    sed -i "s/^TITLE *:= .*/TITLE       := XKPS/; s/^TITLE_ID *:= .*/TITLE_ID    := XKPS00001/; s/^CONTENT_ID *:= .*/CONTENT_ID  := IV0000-XKPS00001_00-XKPS000000000000/" "$PROJ/Makefile"
fi
rm -f "$PROJ/sce_sys/param.sfo" # always rebuilt, so an old TITLE_ID never lingers
if [ -n "$PSDM_SFO_VER" ]; then
    sed -i "s/^VERSION *:= .*/VERSION     := $PSDM_SFO_VER/" "$PROJ/Makefile"
    true
    echo "pkg version (APP_VER): $PSDM_SFO_VER"
fi
mkdir -p "$HERE/build/host/gen"
python3 "$HERE/tools/embed_web.py" "$HERE/web/index.html" "$HERE/build/host/gen/web_index.h" HTML_INDEX
python3 "$HERE/tools/gen_sce_dyn.py"
SRC="$PROJ/ps4dm"
rm -f "$SRC"/*.c "$SRC"/*.cpp "$SRC"/*.h
rm -rf "$SRC/x64/Debug"
mkdir -p "$SRC/x64/Debug"
python3 "$HERE/tools/embed_web.py" "$HERE/certs/mozilla-roots.pem" "$HERE/build/host/gen/certs_pem.h" CERTS_PEM
cp "$HERE/build/host/gen/certs_pem.h" "$SRC/"
# The daemon's own compiled .elf, embedded into the app so it can load one itself straight from the
# console with no PC involved (see dl_self_load_daemon() in src/dl.c) -- --optional means an app
# built before the daemon's own .elf has ever been built just gets an empty (0-length) one instead of
# failing, so this step never blocks a build that does not care about that feature.
python3 "$HERE/tools/embed_web.py" --optional "$HERE/daemon/ps4dm-daemon/ps4dm-daemon.elf" "$HERE/build/host/gen/daemon_elf.h" DAEMON_ELF
cp "$HERE/build/host/gen/daemon_elf.h" "$SRC/"
# XKPS: the screen background art (1920x1080, already in the screen's pixel layout). It lives directly in
# assets/ because LibOrbisPkg's gp4 builder only accepts the directories the project already has.
if [ -f "$HERE/assets/img/bg.bin" ]; then
    cp "$HERE/assets/img/bg.bin" "$PROJ/assets/bg.bin"
    grep -q "assets/bg.bin" "$PROJ/Makefile" || sed -i 's#sce_sys/icon0.png \$(LIBMODULES)#sce_sys/icon0.png assets/bg.bin $(LIBMODULES)#' "$PROJ/Makefile"
    echo "background art: on (assets/bg.bin)"
fi
cp "$HERE"/src/*.c "$HERE"/src/*.cpp "$HERE"/src/*.h "$HERE/build/host/gen/web_index.h" "$SRC/"
cd "$PROJ"
rm -f eboot.bin pkg.gp4 ./*.pkg
export DOTNET_SYSTEM_GLOBALIZATION_INVARIANT=1
export CLR_OPENSSL_VERSION_OVERRIDE=1.1
# The console screen needs the toolchain's video stub library. When it is there the project Makefile gets it in
# its library list (the original is kept as Makefile.orig); when not, the app is built without the screen.
# XKPS: the language standard belongs to each file type -- the app's entry point is main.cpp now
sed -i 's/^CFLAGS      := --target/CFLAGS      := -std=gnu11 --target/' "$PROJ/Makefile"
sed -i 's|^CXXFLAGS    := \$(CFLAGS)|CXXFLAGS    := $(CFLAGS) -std=gnu++17 -fno-exceptions -fno-rtti|' "$PROJ/Makefile"
SCREEN_FLAG=""
VLIB=$(ls "$OO_PS4_TOOLCHAIN"/lib/libSceVideoOut*.so 2>/dev/null | head -n 1)
if [ -n "$VLIB" ]; then
    VNAME=$(basename "$VLIB" .so | sed 's/^lib//')
    if ! grep -q -- "-l$VNAME" "$PROJ/Makefile"; then
        [ -f "$PROJ/Makefile.orig" ] || cp "$PROJ/Makefile" "$PROJ/Makefile.orig"
        sed -i "s/-lkernel/-lkernel -l$VNAME/" "$PROJ/Makefile"
    fi
    if grep -q -- "-l$VNAME" "$PROJ/Makefile"; then SCREEN_FLAG="-DPS4DM_SCREEN"; echo "console screen: on (-l$VNAME)"; fi
fi
[ -n "$SCREEN_FLAG" ] || echo "console screen: OFF (no video library found in the toolchain, or no library list in the Makefile)"
# 0.16.16: the TV's NETWORK card asks libSceNetCtl for cable/Wi-Fi and the network's name. Loading it at run time
# fails inside the app's sandbox (0x80020002 on console, 15/12), so it is linked like the video library.
NETCTL_FLAG=""
if [ -n "$SCREEN_FLAG" ] && [ -f "$OO_PS4_TOOLCHAIN/lib/libSceNetCtl.so" ]; then
    grep -q -- "-lSceNetCtl" "$PROJ/Makefile" || sed -i "s/-lkernel/-lkernel -lSceNetCtl/" "$PROJ/Makefile"
    if grep -q -- "-lSceNetCtl" "$PROJ/Makefile"; then NETCTL_FLAG="-DPS4DM_NETCTL"; echo "network name on the TV: on (-lSceNetCtl)"; fi
fi
# Browser test (src/bprobe.c) and PKG install (src/pkg.c) were both removed (0.15.14): the browser
# test was only ever an experimental probe, and PKG install never once got the console's own
# installer (Bgft) to accept a package on a real device despite many attempts -- see src/pkg.c for
# the full story if this is ever picked up again. Neither needs a library flag here anymore.
echo "PKG install and the browser test are both removed from this build (see src/pkg.c)"
# The tile icon of the package (512x512): the project's own, with the original kept as icon0.png.orig
if [ -f "$HERE/assets/icon0.png" ] && [ -d "$PROJ/sce_sys" ]; then
    [ -f "$PROJ/sce_sys/icon0.png.orig" ] || cp "$PROJ/sce_sys/icon0.png" "$PROJ/sce_sys/icon0.png.orig" 2>/dev/null
    cp "$HERE/assets/icon0.png" "$PROJ/sce_sys/icon0.png" && echo "tile icon: assets/icon0.png"
fi
# 0.16.56: the picture the PS4 shows while the app opens (sce_sys/pic1.png, 1920x1080), in English. The system
# shows it before the app runs and ignores per-language pic1_XX.png (tried on the console, 20/12), so there is one.
# The app takes it away once its own screen is on (screen_hide_splash). The list is rebuilt each time.
sed -i 's# sce_sys/pic1[^ ]*\.png##g' "$PROJ/Makefile"
rm -f "$PROJ"/sce_sys/pic1*.png
# 23/12: a build with the intro animation (see below) opens on its first frame, so the system's
# picture flows into it
PIC1="$HERE/assets/pic1.png"
[ "${PS4DM_INTRO:-1}" = "1" ] && [ -f "$HERE/assets/pic1-intro.png" ] && PIC1="$HERE/assets/pic1-intro.png"
if [ -f "$PIC1" ] && cp "$PIC1" "$PROJ/sce_sys/pic1.png"; then
    sed -i "s#sce_sys/icon0.png \$(LIBMODULES)#sce_sys/icon0.png sce_sys/pic1.png \$(LIBMODULES)#" "$PROJ/Makefile"
fi
grep -q "sce_sys/pic1.png" "$PROJ/Makefile" && echo "launch picture: on (sce_sys/pic1.png)" || echo "launch picture: OFF"
FLAGS="-O2 -DPS4DM_ORBIS -DPS4DM_APP -DPS4DM_NEED_LIBC_SHIMS -DPS4DM_OWN_TLS -DSSL_POOL=4194304 -DHTTP_POOL=4194304"
# 0.16.44: closing the app (Sair, or for an update) asks the system with sceSystemServiceLoadExec("exit"). Just returning
# from main left the app's screen blue until the PS4 noticed (16/12, PS4DM Teste 0.0.1 -> 0.0.2).
SYSSVC_FLAG=""
if [ -f "$OO_PS4_TOOLCHAIN/lib/libSceSystemService.so" ]; then
    grep -q -- "-lSceSystemService" "$PROJ/Makefile" || sed -i "s/-lkernel/-lkernel -lSceSystemService/" "$PROJ/Makefile"
    if grep -q -- "-lSceSystemService" "$PROJ/Makefile"; then SYSSVC_FLAG="-DPS4DM_SYSSVC"; echo "clean exit through the system: on (-lSceSystemService)"; fi
fi
# 0.16.50: the controller, for the TV's update card (X to download/install). Only with the screen; when the
# libraries are missing the card just says to use the page.
PAD_FLAG=""
if [ -n "$SCREEN_FLAG" ] && [ -f "$OO_PS4_TOOLCHAIN/lib/libScePad.so" ] && [ -f "$OO_PS4_TOOLCHAIN/lib/libSceUserService.so" ]; then
    grep -q -- "-lScePad" "$PROJ/Makefile" || sed -i "s/-lkernel/-lkernel -lScePad -lSceUserService/" "$PROJ/Makefile"
    if grep -q -- "-lScePad" "$PROJ/Makefile"; then PAD_FLAG="-DPS4DM_PAD"; echo "controller on the TV's update card: on (-lScePad -lSceUserService)"; fi
fi
# 23/12: the 3-second intro animation with sound (assets/intro_pt/en/tr.bin, made by tools/make_intro.py). In every build
# since 0.16.58; PS4DM_INTRO=0 leaves it out.
INTRO_FLAG=""
sed -i "s/ -lSceAudioOut//" "$PROJ/Makefile"
rm -f "$SRC/intro_bin.h" "$PROJ"/assets/videos/intro*.bin
if [ "${PS4DM_INTRO:-1}" = "1" ] && [ -n "$SCREEN_FLAG" ] && [ -f "$HERE/assets/intro_pt.bin" ] && [ -f "$OO_PS4_TOOLCHAIN/lib/libSceAudioOut.so" ]; then
    # a file in the package (/app0/assets/videos/intro_<language>.bin), read when the app opens: the 1080p animation is too big to
    # build into the program
    mkdir -p "$PROJ/assets/videos" && cp "$HERE"/assets/intro_*.bin "$PROJ/assets/videos/"
    sed -i "s/-lkernel/-lkernel -lSceAudioOut/" "$PROJ/Makefile"
    INTRO_FLAG="-DPS4DM_INTRO"
    echo "INTRO ANIMATION: on (-lSceAudioOut)"
fi
if ! make EXTRAFLAGS="$FLAGS $SCREEN_FLAG $NETCTL_FLAG $SYSSVC_FLAG $PAD_FLAG $TEST_FLAGS $INTRO_FLAG"; then
    if [ -n "$SCREEN_FLAG" ]; then
        echo "The build with the console screen failed: trying again without it"
        [ -f "$PROJ/Makefile.orig" ] && cp "$PROJ/Makefile.orig" "$PROJ/Makefile"
        rm -rf ps4dm/x64/Debug
        make EXTRAFLAGS="$FLAGS $TEST_FLAGS"
    else
        exit 1
    fi
fi
# 0.16.60: fstatat() is an empty stub in the toolchain's C library: linked in, some lstat/fstatat call always fails
if nm "$SRC/x64/Debug/ps4dm.elf" | grep -q ' fstatat$'; then
    echo "ERROR: the app links the C library's empty fstatat() -- see lstat() in src/compat.c"
    exit 1
fi
ls -la ./*.pkg
# The pkg itself always keeps the same name (its CONTENT_ID, which must stay fixed so installing a
# new build updates the same app on the PS4 instead of installing a second copy) -- so also leave a
# copy next to it named after this build's version, to tell builds apart in the Downloads folder.
PKGFILE=$(ls ./*.pkg 2>/dev/null | head -n 1)
PSDM_VER=$(sed -n 's/.*PSDM_VERSION *"\([^"]*\)".*/\1/p' "$HERE/src/version.h" | head -n 1)
if [ "${PS4DM_TEST:-}" = "1" ] && [ -n "$PKGFILE" ]; then
    cp "$PKGFILE" "$HERE/PS4DM-TESTE-$TV.pkg"
    echo "test app copied to $HERE/PS4DM-TESTE-$TV.pkg"
    exit 0
fi
if [ -n "$PKGFILE" ] && [ -n "$PSDM_VER" ]; then
    cp "$PKGFILE" "$HERE/XKPS-$PSDM_VER.pkg"
    echo "also copied to $HERE/XKPS-$PSDM_VER.pkg"
fi
