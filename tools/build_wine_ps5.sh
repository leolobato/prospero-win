#!/bin/sh
# SPDX-License-Identifier: LGPL-2.1-or-later
#
# Cross-build Wine's Unix side (ntdll.so, win32u.so, wineserver) for the PS5.
#
# The pinned Wine revision is copied into a private work tree, the patch
# series in wine/patches is applied in numeric order, and the copy is
# configured for FreeBSD with the PS5 payload SDK: the PS5 compiler defines
# __FreeBSD__ and ships FreeBSD headers, so Wine takes its FreeBSD paths
# (kqueue, sysctl) and __PROSPERO__ selects the PS5 patches. PE modules come
# from the host build (tools/build_wine_runtime.sh), whose tools/ directory
# also supplies winebuild and widl, except the few a patch changes
# (PE_TARGETS), which are built here from the patched tree for both
# architectures into <work>/pe.
#
# Patch numbers are owned by range: 0100-0499 services, loader and
# presentation; 0500-0899 execution core (signals, TEB, virtual memory);
# 0900-0999 shared clock and input fast paths; 1000-1999 later changes of any
# kind, once 0100-0999 had no room left after the patches they build on.
#
# Two links follow. The ELF link builds Wine's own targets against the
# payload SDK and reports, rather than fails on, unresolved symbols. The PRX
# link is what the console loads: ntdll, win32u and the in-process
# wineserver (patch 0110) linked against the
# title's stub libraries with the PS5 shims in wine/ps5 and a generated
# export descriptor, then converted and signed with ps5-native-tool into
# <work>/prx/sce_module. Both are measured in <work>/report.json. Module
# conversion needs a foundation with module export publishing and name-form
# export hashes (its branch exp/prx-module, or that branch rebased onto the
# foundation's main: MODULE_EXPORTS_COMMITS); the
# title's pinned foundation predates it, so --prx-foundation names that checkout, and without it the
# PRX link is skipped and says why.
#
# Vulkan (patches 0450-0460): win32u dlopens libvulkan.so, which pw_wine_dl
# turns into libvulkan.prx, the PS5 Vulkan driver (ps5vk) linked from its SDK
# (--ps5vk-sdk, a dist-sdk directory: lib/libps5vk.a, lib/libpsbc.a and the
# AGC import facades). Without it libvulkan.prx is skipped and Vulkan
# reports no driver; winevulkan.prx, Wine's Vulkan Unix side, is built
# either way. ps5vk is GPL-3.0-or-later: a title that ships libvulkan.prx
# ships a GPL work (see its SDK's LICENSE). --radv DIR links RADV (Mesa's
# AMD driver, MIT) instead: DIR is a PS5_Vulkan checkout whose
# tools/build-radv.sh release has built its pinned PS5_Mesa revision, linked
# by tools/link_radv_prx.sh. The two options are exclusive.
# OpenGL is not part of this build: games draw it through Mesa's Zink, a
# Windows opengl32.dll built by tools/build_mesa_zink.sh, on top of Vulkan.
#
# TLS (patches 0877 and 0878): when tools/build_tls_ps5.sh has built its
# static GnuTLS and nettle (<work>/tls/root, or PROSPERO_TLS_ROOT), Wine is
# configured with them, secur32.so is built, and two more modules are
# linked: libgnutls.prx from the archives, exporting what schannel and
# crypt32 dlsym, and secur32.prx, schannel's Unix side. The root
# certificates crypt32 reads beside the runtime come from the bundle that
# build pinned (or PROSPERO_CA_BUNDLE), and the licence texts it staged
# travel with the modules for tools/package_release.sh. Without the TLS
# build Wine is configured --without-gnutls, as before.
#
# The PE modules build in one make run, so they share the jobs instead of
# building one module at a time. They are reproducible: the assembler gets
# the work folder's prefix map too (an earlier, broader map from a compiler
# wrapper would win there otherwise, since the assembler takes the first
# match), and the linker stamps SOURCE_DATE_EPOCH, by default the pinned
# Wine commit's time, instead of the time of the build. A build of the same
# inputs in any work folder gives the same bytes, so builds can be compared
# module by module.
#
# --ccache (or PROSPERO_CCACHE=1) compiles Wine's Unix side and the PE
# modules through ccache, for development builds. Since the output does not
# depend on the work folder, objects are shared between work folders: ccache
# gets the work folder as its base directory, does not hash the current
# directory, and leaves out of its hash the prefix maps, which only rename
# the work folder (or a wrapper's folder) to a fixed name. The base
# directory makes ccache hand the compiler relative paths (../source/...), so
# ".." is mapped to the same fixed name as the work folder: the objects,
# __FILE__ strings included, are the ones a build without ccache makes. A
# release is built without it.
#
# Input key: a successful build from a clean checkout writes
# <work>/input-key, a hash of everything the build reads (this checkout's
# tree, the Wine commit, the SDK, the host tools, the compilers, the PRX
# foundation, the Vulkan driver, the media and TLS roots), and the material
# it hashes to <work>/input-key.txt. --print-input-key prints the key for
# the given arguments and builds nothing, so a caller can reuse a finished
# work folder whose input-key matches instead of building it again.
#
# Usage:
#   tools/build_wine_ps5.sh [--check-patches] [--print-input-key] [--ccache] [--patches DIR] [--work DIR]
#       [--source DIR] [--host-tools DIR] [--foundation DIR] [--sdk DIR]
#       [--prx-foundation DIR] [--ps5vk-sdk DIR | --radv DIR] [--media-root DIR] [--jobs N]
set -eu

WINE_COMMIT=490f6d5dcbb2a5047345b8af88d114bbcaad69a8
# The name-form export hash: exp/prx-module's merge, and the same change
# rebased onto the foundation's main (it converts every module byte for byte
# the same). Either one must be in the foundation's history.
MODULE_EXPORTS_COMMITS="30597512539e7edfde079cbcaf4a626bc0a948c5 e879c08a408ac17186b4736d86f67bcc1aa9dab8"
# FreeType draws Wine's text. It is built from a pinned release with the
# payload SDK and linked into libfreetype.prx, which Wine's own
# dlopen("libfreetype.so") loads through pw_wine_dl, next to ntdll.prx.
FREETYPE_VERSION=2.15.0
FREETYPE_SHA256=93cd47eb719c325107f2d3cf087d06299e944c3b48a40b55537302304dea1dd5
FREETYPE_URL=https://download.savannah.gnu.org/releases/freetype/freetype-$FREETYPE_VERSION.tar.xz
# Only what Wine's fonts need: TrueType/CFF/Type 1 outlines, Windows .fon
# bitmaps, hinting and the two rasterisers; gzip (FreeType's own zlib copy)
# for the compressed WOFF tables sfnt reads.
FREETYPE_UNITS="base/ftsystem base/ftinit base/ftdebug base/ftbase base/ftbbox base/ftbitmap
 base/ftglyph base/ftmm base/ftsynth base/fttype1 base/ftfstype base/ftgasp base/ftwinfnt
 autofit/autofit truetype/truetype type1/type1 cff/cff winfonts/winfnt psaux/psaux
 psnames/psnames pshinter/pshinter sfnt/sfnt smooth/smooth raster/raster gzip/ftgzip"
# The functions dlls/win32u/freetype.c and dlls/dwrite/freetype.c load with
# dlsym.
FREETYPE_EXPORTS="FT_Activate_Size FT_Done_Face FT_Done_FreeType FT_Done_Glyph FT_Done_Size
 FT_Get_Glyph FT_Get_Kerning FT_Glyph_Copy FT_Glyph_Get_CBox FT_Glyph_Transform FT_New_Size
 FT_Outline_Copy FT_Outline_Decompose FT_Outline_Done FT_Outline_EmboldenXY FT_Outline_New
 FT_Get_Char_Index FT_Get_First_Char FT_Get_Next_Char
 FT_Get_Sfnt_Name FT_Get_Sfnt_Name_Count FT_Get_Sfnt_Table FT_Get_TrueType_Engine_Type
 FT_Get_WinFNT_Header FT_Init_FreeType FT_Library_SetLcdFilter FT_Library_Version
 FT_Load_Glyph FT_Load_Sfnt_Table FT_Matrix_Multiply FT_MulDiv FT_MulFix FT_New_Face
 FT_New_Memory_Face FT_Outline_Embolden FT_Outline_Get_Bitmap FT_Outline_Get_CBox
 FT_Outline_Transform FT_Outline_Translate FT_Property_Set FT_Render_Glyph FT_Set_Charmap
 FT_Set_Pixel_Sizes FT_Vector_Length FT_Vector_Transform FT_Vector_Unit"
TARGETS="dlls/ntdll/ntdll.so dlls/win32u/win32u.so server/wineserver dlls/winevulkan/winevulkan.so
 dlls/opengl32/opengl32.so dlls/ws2_32/ws2_32.so dlls/crypt32/crypt32.so dlls/dwrite/dwrite.so
 dlls/winebus.sys/winebus.so dlls/nsiproxy.sys/nsiproxy.so dlls/dnsapi/dnsapi.so"
# The PE modules the patches change: every xinput built from xinput1_3's
# source reads the title's controller (patch 0470); xinput9_1_0 forwards to
# xinput1_4. quartz: its renderers wait for a state change without the filter
# lock (patch 0700). winevulkan: emit its PE thunks alongside the Unix side so command-stream
# hooks and dispatch table capability checks come from the same source.
# xaudio2_* and xactengine*: they link Wine's static FAudio, whose resampler
# wrote past its buffer (patch 0972).
# kernelbase: no debugger start in a title (patch 0971).
# ntoskrnl.exe, winebus.sys and setupapi: the game hosts the controller's HID
# drivers and installs them without a service manager (patches 0951-0954).
# A module with no extension is a .dll. wow64win (x86_64 only): a 32-bit
# game's hidclass sends hardware input through it (patch 0955). gdi32: a
# window keeps its pixel format with a native opengl32 (patch 0956).
# kernelbase: the computer name without wineboot's volatile key (patch 0957).
# kernelbase: drives found by their roots without a mount manager (patch 0977).
# wined3d: it carries vkd3d-shader, which d3dcompiler uses to compile D3DX
# effects with samplers and in-pass shaders (patches 0959-0963).
# hidclass.sys: the minidriver hears when a device is first opened (patch 0966).
# d3dx9_24 to d3dx9_43, all built from d3dx9_36's source: the effect compiler
# compiles a function of its source (patch 1001).
# ntoskrnl.exe and ntdll: the game hosts nsiproxy too (patch 1003). dnsapi:
# it fails its calls when its Unix side (libresolv) did not load (patch 1004).
# iphlpapi: it lists the adapters without DNS servers when DnsQueryConfig
# fails (patch 1018).
# sechost: it delivers the device events of the drivers the game hosts, which
# ntoskrnl queues there (patch 1041); the two change together.
# amd_ags_x64 (x86_64 only, as the games that load it): a new module, the AMD
# GPU Services library on Vulkan (patch 1042).
# wintrust: WinVerifyTrust trusts the code-signing roots TLS bundles leave out
# (patch 1051).
# d3dx11_43: D3DX11CreateShaderResourceViewFromMemory makes the texture and its
# view (patch 1052). d3dx11_42 imports it from there.
# colorcnv: the colour converter takes EVR video samples (patch 1065).
# resampledmo: the resampler's time base no longer overflows at 48 kHz (patch
# 1067).
# advapi32: the credential functions use the registry store alone when no
# mount manager runs, as in a title (patch 1075).
PE_MODULES="ntdll win32u xinput1_1 xinput1_2 xinput1_3 xinput1_4 xinputuap quartz winevulkan kernelbase ntoskrnl.exe winebus.sys hidclass.sys setupapi gdi32 wined3d rtworkq msvcp80 msvcp90 dnsapi iphlpapi sechost wintrust colorcnv resampledmo advapi32"
PE_MODULES="$PE_MODULES xaudio2_0 xaudio2_1 xaudio2_2 xaudio2_3 xaudio2_4 xaudio2_5 xaudio2_6 xaudio2_7 xaudio2_8 xaudio2_9 xactengine2_0 xactengine2_4 xactengine2_7 xactengine2_9 xactengine3_0 xactengine3_1 xactengine3_2 xactengine3_3 xactengine3_4 xactengine3_5 xactengine3_6 xactengine3_7"
PE_MODULES="$PE_MODULES d3dx9_24 d3dx9_25 d3dx9_26 d3dx9_27 d3dx9_28 d3dx9_29 d3dx9_30 d3dx9_31 d3dx9_32 d3dx9_33 d3dx9_34 d3dx9_35 d3dx9_36 d3dx9_37 d3dx9_38 d3dx9_39 d3dx9_40 d3dx9_41 d3dx9_42 d3dx9_43 d3dx11_43"
# Everything optional but FreeType (built below) is off: the console has none
# of these libraries, and a configure-time probe against the payload SDK must
# not pick up host headers.
CONFIGURE_ARGS="--host=x86_64-unknown-freebsd11 --build=x86_64-pc-linux-gnu
 --enable-archs=i386,x86_64 --disable-tests --without-x
 --without-fontconfig --without-alsa --without-pulse
 --without-dbus --without-gstreamer --without-sdl --without-udev --without-usb
 --without-v4l2 --without-wayland --without-opengl --without-oss
 --without-pcap --without-pcsclite --without-sane --without-krb5 --without-gphoto
 --without-netapi --without-inotify --without-capi --without-cups --without-gssapi
 --without-ffmpeg"

root=$(CDPATH= cd -- "$(dirname -- "$0")/.." && pwd)
patches=$root/wine/patches
work=${PROSPERO_WINE_PS5_WORK:-$root/.deps/wine-ps5}
source_dir=${PROSPERO_WINE_SOURCE:-$root/.deps/wine/source}
host_tools=${PROSPERO_WINE_BUILD:-$root/.deps/wine/build}
foundation=${PS5_NATIVE_FOUNDATION:-$root/.deps/ps5-native-app-boilerplate}
sdk=${PS5_PAYLOAD_SDK:-}
prx_foundation=${PS5_PRX_FOUNDATION:-}
ps5vk_sdk=${PS5VK_SDK:-}
radv=${PROSPERO_RADV:-}
media_root=${PROSPERO_MEDIA_ROOT:-}
jobs=$(getconf _NPROCESSORS_ONLN 2>/dev/null || echo 4)
check_only=0
print_key=0
ccache=${PROSPERO_CCACHE:-0}

fail() { echo "build_wine_ps5: $*" >&2; exit 1; }
while [ $# -gt 0 ]; do
    case $1 in
    --check-patches) check_only=1 ;;
    --print-input-key) print_key=1 ;;
    --ccache) ccache=1 ;;
    --patches) patches=$2; shift ;;
    --work) work=$2; shift ;;
    --source) source_dir=$2; shift ;;
    --host-tools) host_tools=$2; shift ;;
    --foundation) foundation=$2; shift ;;
    --sdk) sdk=$2; shift ;;
    --prx-foundation) prx_foundation=$2; shift ;;
    --ps5vk-sdk) ps5vk_sdk=$2; shift ;;
    --radv) radv=$2; shift ;;
    --media-root) media_root=$2; shift ;;
    --jobs) jobs=$2; shift ;;
    *) fail "unknown argument $1" ;;
    esac
    shift
done

[ -z "$ps5vk_sdk" ] || [ -z "$radv" ] || fail "--ps5vk-sdk and --radv both name libvulkan.prx; give one"

# The series: NNNN-lower-case-name.patch, unique numbers below 1000, each a
# mail-formatted patch with a subject. Printed in the order it is applied.
series() {
    [ -d "$patches" ] || fail "no patch directory $patches"
    last=-1
    for patch in $(cd "$patches" && ls | LC_ALL=C sort); do
        case $patch in
        [0-9][0-9][0-9][0-9]-*.patch) ;;
        *) fail "unexpected file in the patch series: $patch" ;;
        esac
        printf '%s\n' "$patch" | grep -Eq '^[0-9]{4}-[a-z0-9][a-z0-9-]*\.patch$' ||
            fail "patch name must be NNNN-lower-case-words.patch: $patch"
        number=$(printf '%s' "$patch" | cut -c1-4 | sed 's/^0*//')
        number=${number:-0}
        [ "$number" -ge 100 ] && [ "$number" -le 1999 ] ||
            fail "patch number outside 0100-1999: $patch"
        [ "$number" -ne "$last" ] || fail "duplicate patch number: $patch"
        last=$number
        grep -q '^Subject: ' "$patches/$patch" || fail "patch has no Subject: $patch"
        printf '%s\n' "$patch"
    done
}

ordered=$(series)
if [ "$check_only" -eq 1 ]; then
    printf '%s\n' "$ordered"
    exit 0
fi

sdk=${sdk:-$foundation/.deps/native/ps5-payload-sdk}
[ -x "$sdk/bin/prospero-clang" ] || fail "no PS5 payload SDK at $sdk"
[ -x "$host_tools/tools/winebuild/winebuild" ] ||
    fail "no host Wine tools at $host_tools (run tools/build_wine_runtime.sh)"
[ "$(git -C "$source_dir" rev-parse HEAD 2>/dev/null)" = "$WINE_COMMIT" ] ||
    fail "$source_dir is not the pinned Wine revision $WINE_COMMIT"

# The PE link time: the caller's SOURCE_DATE_EPOCH, or the pinned Wine
# commit's time, so the bytes depend on the inputs, not on the clock.
pe_epoch=${SOURCE_DATE_EPOCH:-$(git -C "$source_dir" log -1 --format=%ct "$WINE_COMMIT")}

# digest PATH...: one hash of each file, or of every file under each
# directory (names relative to it, contents, in a fixed order); an absent
# PATH counts as absent.
digest() {
    for dir in "$@"; do
        if [ -f "$dir" ]; then
            sha256sum < "$dir"
        elif [ -d "$dir" ]; then
            (cd "$dir" && find -L . -type f -print0 | LC_ALL=C sort -z | xargs -0 -r sha256sum)
        else
            echo "absent"
        fi
    done | sha256sum | cut -c1-64
}
# tool_id COMMAND: the file it runs (a wrapper counts: it can add flags) and
# its version.
tool_id() {
    path=$(command -v "$1" 2>/dev/null) || { echo "$1 absent"; return; }
    printf '%s %s %s\n' "$1" "$(sha256sum < "$path" | cut -c1-64)" "$("$path" --version 2>&1 | head -n 1)"
}
# compiler_id COMMAND: tool_id, every program the driver runs for a compile
# (its -### lines), and its own headers and runtime: clang's resource folder,
# or gcc's libgcc folder, target folder, assembler and linker.
compiler_id() {
    tool_id "$1"
    path=$(command -v "$1" 2>/dev/null) || return 0
    "$path" -### -c -x c /dev/null -o /dev/null 2>&1 |
        sed -n 's|^ "\{0,1\}\(/[^" ]*\).*|\1|p' | while IFS= read -r program; do
            echo "runs $program $(digest "$program")"
        done
    if "$path" --version 2>&1 | head -n 1 | grep -q clang; then
        echo "resource $(digest "$("$path" -print-resource-dir 2>/dev/null)")"
    else
        echo "libgcc $(digest "$(dirname "$("$path" -print-libgcc-file-name 2>/dev/null)")")"
        echo "target $(digest "$(dirname "$path")/../$("$path" -dumpmachine 2>/dev/null)")"
        for program in as ld; do
            program=$("$path" -print-prog-name=$program 2>/dev/null) || program=absent
            case $program in
            /*) ;;
            *) program=$(command -v "$program" 2>/dev/null) || program=absent ;;
            esac
            echo "$program $(digest "$program")"
        done
    fi
}
# The input key's material, or nothing when this checkout has changes git
# does not record (they would not be in the tree hash).
input_material() {
    [ -z "$(git -C "$root" status --porcelain 2>/dev/null)" ] || return 0
    tree=$(git -C "$root" rev-parse 'HEAD^{tree}' 2>/dev/null) || return 0
    key_prx_foundation=${prx_foundation:-$foundation}
    key_tls=${PROSPERO_TLS_ROOT:-$work/tls/root}
    key_ca=${PROSPERO_CA_BUNDLE:-$key_tls/ca-certificates.crt}
    echo "build_wine_ps5 input key 1"
    echo "tree $tree"
    echo "wine $WINE_COMMIT"
    echo "patches $(digest "$patches")"
    echo "sdk $(digest "$sdk/bin" "$sdk/target" "$sdk/ldscripts")"
    compiler_id "$sdk/bin/prospero-clang"
    echo "host-tools $(digest "$host_tools/tools")"
    compiler_id i686-w64-mingw32-gcc
    compiler_id x86_64-w64-mingw32-gcc
    tool_id i686-w64-mingw32-ld
    tool_id x86_64-w64-mingw32-ld
    tool_id make
    tool_id python3
    echo "prx-tool $(digest "$key_prx_foundation/build/host/ps5-native-tool" "$key_prx_foundation/tooling/native/ps5-pie.ld")"
    if [ -n "$ps5vk_sdk" ]; then
        echo "ps5vk $(digest "$ps5vk_sdk/lib")"
    elif [ -n "$radv" ]; then
        echo "radv $(digest "$radv/.deps/native/radv-release" "$radv/.deps/native/ps5-payload-sdk" "$radv/tools" "$radv/vendor/ps5/sdk/stubs")"
    fi
    [ -z "$media_root" ] || echo "media $(digest "$media_root")"
    echo "tls $(digest "$key_tls") ca $(digest "$key_ca")"
    echo "cflags ${CFLAGS-default}"
    # What the compilers and linkers also read from the environment.
    echo "env $(env | LC_ALL=C sort | grep -E '^(CPATH|C_INCLUDE_PATH|CPLUS_INCLUDE_PATH|LIBRARY_PATH|GCC_EXEC_PREFIX|COMPILER_PATH|CPPFLAGS|LDFLAGS|LD_LIBRARY_PATH)=' | tr '\n' ' ' || true)"
    echo "ccache $ccache"
    echo "epoch $pe_epoch"
    echo "host $(uname -sm)"
}
material=$(input_material)
input_key=
[ -z "$material" ] || input_key=$(printf '%s\n' "$material" | sha256sum | cut -c1-64)
if [ "$print_key" -eq 1 ]; then
    [ -n "$input_key" ] || fail "$root has uncommitted changes: no input key"
    printf '%s\n' "$input_key"
    exit 0
fi

# A private copy keeps the shared checkout pristine for the host build.
mkdir -p "$work"
rm -f "$work/input-key" "$work/input-key.txt"

# FreeType, once per pinned release: a static archive for configure and the
# objects the PRX stage links. PROSPERO_FREETYPE_TARBALL names a local copy.
ft=$work/freetype
ft_stamp=$(printf '%s\n' "$FREETYPE_SHA256" "$FREETYPE_UNITS" | sha256sum | cut -c1-64)
if [ "$(cat "$ft/.prospero-stamp" 2>/dev/null)" != "$ft_stamp" ]; then
    rm -rf "$ft"
    mkdir -p "$ft/src" "$ft/obj" "$ft/config"
    tarball=${PROSPERO_FREETYPE_TARBALL:-$ft/freetype-$FREETYPE_VERSION.tar.xz}
    [ -f "$tarball" ] || curl -sSfL -o "$tarball" "$FREETYPE_URL" ||
        fail "cannot download $FREETYPE_URL"
    [ "$(sha256sum "$tarball" | cut -c1-64)" = "$FREETYPE_SHA256" ] ||
        fail "$tarball does not match FreeType $FREETYPE_VERSION's pinned SHA-256"
    tar -xJf "$tarball" -C "$ft/src" --strip-components=1
    cat > "$ft/config/ftmodule_ps5.h" <<'EOF'
FT_USE_MODULE( FT_Module_Class, autofit_module_class )
FT_USE_MODULE( FT_Driver_ClassRec, tt_driver_class )
FT_USE_MODULE( FT_Driver_ClassRec, t1_driver_class )
FT_USE_MODULE( FT_Driver_ClassRec, cff_driver_class )
FT_USE_MODULE( FT_Driver_ClassRec, winfnt_driver_class )
FT_USE_MODULE( FT_Module_Class, psaux_module_class )
FT_USE_MODULE( FT_Module_Class, psnames_module_class )
FT_USE_MODULE( FT_Module_Class, pshinter_module_class )
FT_USE_MODULE( FT_Module_Class, sfnt_module_class )
FT_USE_MODULE( FT_Renderer_Class, ft_smooth_renderer_class )
FT_USE_MODULE( FT_Renderer_Class, ft_raster1_renderer_class )
EOF
    for unit in $FREETYPE_UNITS; do
        "$sdk/bin/prospero-clang" -std=c99 -O2 -fPIC -DFT2_BUILD_LIBRARY \
            '-DFT_CONFIG_MODULES_H=<ftmodule_ps5.h>' -I"$ft/config" -I"$ft/src/include" \
            -c "$ft/src/src/$unit.c" -o "$ft/obj/$(basename "$unit").o" ||
            fail "cannot compile FreeType $unit.c"
    done
    "$sdk/bin/llvm-ar" rcs "$ft/libfreetype.a" "$ft"/obj/*.o
    echo "$ft_stamp" > "$ft/.prospero-stamp"
    echo "built FreeType $FREETYPE_VERSION"
fi
# TLS for schannel (secur32) and crypt32's PKCS#12: tools/build_tls_ps5.sh's
# static GnuTLS, linked into libgnutls.prx, which Wine's dlopen("libgnutls.so")
# loads through pw_wine_dl. Without it, as before, there is no schannel.
# Either way the configure arguments, and so the stamp, differ from the
# series' earlier --without-gnutls: a build tree from before reconfigures
# and rebuilds once.
tls=${PROSPERO_TLS_ROOT:-$work/tls/root}
ca_bundle=${PROSPERO_CA_BUNDLE:-$tls/ca-certificates.crt}
if [ -f "$tls/lib/libgnutls.a" ]; then
    # configure reads these from the environment (its precious variables).
    GNUTLS_CFLAGS="-I$tls/include"
    GNUTLS_LIBS="-L$tls/lib -lgnutls -lhogweed -lnettle"
    export GNUTLS_CFLAGS GNUTLS_LIBS
    gnutls_args="ac_cv_lib_soname_gnutls=libgnutls.so"
    TARGETS="$TARGETS dlls/secur32/secur32.so"
else
    gnutls_args="--without-gnutls"
fi
# Media is opt-in until real game acceptance. Reject host or incomplete
# prefixes rather than silently configuring out the backend.
media_ldlibs=
if [ -n "$media_root" ]; then
    python3 "$root/tools/media_link_flags.py" "$media_root" > "$work/media-flags.json" ||
        fail "invalid target media prefix"
    GSTREAMER_CFLAGS=$(python3 -c 'import json,sys; print(json.load(open(sys.argv[1]))["cflags"])' "$work/media-flags.json")
    GSTREAMER_LIBS=$(python3 -c 'import json,sys; print(json.load(open(sys.argv[1]))["libs"])' "$work/media-flags.json")
    media_ldlibs=$(python3 -c 'import json,sys; print(json.load(open(sys.argv[1]))["ldlibs"])' "$work/media-flags.json")
    export GSTREAMER_CFLAGS GSTREAMER_LIBS
    CONFIGURE_ARGS=$(printf '%s' "$CONFIGURE_ARGS" | sed 's/--without-gstreamer/--with-gstreamer/')
    TARGETS="$TARGETS dlls/winegstreamer/winegstreamer.so"
    PE_MODULES="$PE_MODULES winegstreamer"
fi
tree=$work/source
if [ ! -d "$tree/.git" ]; then
    git clone -q --shared --no-checkout "$source_dir" "$tree"
fi
git -C "$tree" checkout -q --force "$WINE_COMMIT"
git -C "$tree" clean -q -fdx
for patch in $ordered; do
    git -C "$tree" apply --index "$patches/$patch" || fail "patch does not apply: $patch"
    echo "applied $patch"
done
# The runtime keeps stock Wine's PE modules that no patch changes, and a kit
# can keep modules of an earlier build: they send server requests by the
# numbers and layouts they were built with, so the patches may only add to
# stock Wine's protocol (#894: patch 1021 renumbered the requests, and every
# game crashed in an ntoskrnl.exe built before it).
python3 "$root/tools/check_server_protocol.py" "$source_dir" "$tree" ||
    fail "the patches change stock Wine's server protocol"

# Stage Vulkan batching after the complete patch series. Failure must stop the
# build before either half can be emitted with a different dispatch table.
python3 "$root/tools/stage_vk_batch.py" --source "$tree" --repo "$root" ||
    fail "cannot stage Vulkan command-stream runtime"

# Stage the pointer-free shared-clock ABI used by PE32 and the provider.
cp "$root/wine/ps5/time/pw_qpc_clock.h" "$tree/dlls/ntdll/pw_qpc_clock.h" ||
    fail "cannot stage shared-clock ABI"
cp "$root/wine/ps5/menu/pw_title_menu.h" "$tree/dlls/ntdll/pw_title_menu.h" ||
    fail "cannot stage title-menu ABI"
cp "$root/wine/ps5/menu/pw_title_notify.h" "$tree/dlls/ntdll/pw_title_notify.h" ||
    fail "cannot stage title-notify ABI"
cp "$root/wine/ps5/input/pw_key_shared.h" "$tree/dlls/win32u/pw_key_shared.h" ||
    fail "cannot stage shared-input ABI"
cp "$root/wine/ps5/input/pw_usb_hid.h" "$tree/dlls/winebus.sys/pw_usb_hid.h" ||
    fail "cannot stage USB HID interface"
cp "$root/native/pw_rumble.h" "$tree/dlls/winebus.sys/pw_rumble.h" ||
    fail "cannot stage rumble hold interface"

cflags=${CFLAGS:--g -O2}
# __FILE__ is also used in runtime diagnostics, so stripping debug sections
# cannot remove build-machine paths from the packaged DLLs.
cflags="$cflags -ffile-prefix-map=$work=/build/prospero-wine -fmacro-prefix-map=$work=/build/prospero-wine"
if [ -n "$media_root" ]; then
    cflags="$cflags -ffile-prefix-map=$media_root=/build/media -fmacro-prefix-map=$media_root=/build/media"
fi

# Compiler cache (--ccache): see the top of this file.
cc_launcher=
if [ "$ccache" = 1 ]; then
    command -v ccache > /dev/null 2>&1 || fail "--ccache: no ccache on PATH"
    cc_launcher="ccache "
    CCACHE_BASEDIR=$work
    CCACHE_NOHASHDIR=1
    CCACHE_IGNOREOPTIONS="${CCACHE_IGNOREOPTIONS:+$CCACHE_IGNOREOPTIONS }-ffile-prefix-map=* -fmacro-prefix-map=* -fdebug-prefix-map=* -Wa,--debug-prefix-map=*"
    export CCACHE_BASEDIR CCACHE_NOHASHDIR CCACHE_IGNOREOPTIONS
    # ccache passes paths under the work folder relative to build/.
    cflags="$cflags -ffile-prefix-map=..=/build/prospero-wine -fmacro-prefix-map=..=/build/prospero-wine"
    # The maps are out of the hash, so a change to them, or to how this
    # script compiles, must not reuse old objects: the namespace (part of
    # every hash) is this script and the flags, with the work folder named
    # by a placeholder so that work folders still share it.
    CCACHE_NAMESPACE=build_wine_ps5-$({ cat "$0"; printf '%s\n' "$cflags" | sed "s|$work|@WORK@|g"; } |
        sha256sum | cut -c1-16)
    export CCACHE_NAMESPACE
fi

# Reconfigure whenever the patches, staged Vulkan sources or arguments change.
stamp=$(
    { printf '%s\n' "$WINE_COMMIT" "$CONFIGURE_ARGS" "$sdk" "$FREETYPE_SHA256" \
        "$cflags" "$gnutls_args" "${GNUTLS_LIBS:-}" "ccache=$ccache" \
        "${GSTREAMER_CFLAGS:-}" "${GSTREAMER_LIBS:-}" \
        "ac_cv_lib_soname_freetype=libfreetype.so" "ac_cv_lib_soname_vulkan=libvulkan.so" \
        "ac_cv_have_resolv=none required"
      for patch in $ordered; do cat "$patches/$patch"; done
      cat "$root/tools/stage_vk_batch.py" "$root/tools/generate_vk_codecs.py" "$root"/wine/ps5/pw_vk_*.[ch] \
          "$root"/wine/ps5/vulkan/*.[ch] "$root/wine/ps5/time/pw_qpc_clock.h" "$root/wine/ps5/input/pw_key_shared.h" \
          "$root/wine/ps5/menu/pw_title_menu.h" "$root/wine/ps5/menu/pw_title_notify.h"; } | sha256sum | cut -c1-64)
build=$work/build
if [ ! -f "$build/Makefile" ] || [ "$(cat "$build/.prospero-stamp" 2>/dev/null)" != "$stamp" ]; then
    rm -rf "$build"
    mkdir -p "$build"
    # FreeType is found by its flags; its soname is the name Wine dlopens,
    # which pw_wine_dl turns into libfreetype.prx beside ntdll.prx. Extra
    # arguments: the PE compilers behind ccache.
    run_configure() {
        # shellcheck disable=SC2086
        (cd "$build" && "$tree/configure" $CONFIGURE_ARGS CC="$cc_launcher$sdk/bin/prospero-clang" \
            CFLAGS="$cflags" \
            FREETYPE_CFLAGS="-I$ft/src/include" FREETYPE_LIBS="$ft/libfreetype.a" \
            ac_cv_lib_soname_freetype=libfreetype.so ac_cv_lib_soname_vulkan=libvulkan.so \
            ac_cv_have_resolv="none required" \
            $gnutls_args --with-wine-tools="$host_tools" "$@" > "$work/configure.log" 2>&1) ||
            fail "configure failed; see $work/configure.log"
    }
    if [ -n "$cc_launcher" ]; then
        run_configure i386_CC="${cc_launcher}i686-w64-mingw32-gcc" x86_64_CC="${cc_launcher}x86_64-w64-mingw32-gcc"
    else
        run_configure
    fi
    echo "$stamp" > "$build/.prospero-stamp"
fi

# The SDK's libc carries the math functions, but win32u links -lm by name;
# libunwind.a names pthread as a dependent library, which the title's
# libkernel stubs provide.
mkdir -p "$work/ps5lib"
for library in libm libpthread; do
    [ -f "$work/ps5lib/$library.a" ] || "$sdk/bin/llvm-ar" rcs "$work/ps5lib/$library.a"
done
# The heap (wine/ps5) serves the malloc family. ntdll.so links and exports
# it, so win32u.so binds to the same instance through its ntdll.so import;
# the in-process wineserver has its own copy.
mkdir -p "$work/heap"
heap=""
for unit in pw_wine_heap pw_wine_heap_libc; do
    "$sdk/bin/prospero-clang" -std=c11 -O2 -Wall -Wextra -Werror -fPIC \
        -c "$root/wine/ps5/$unit.c" -o "$work/heap/$unit.o" || fail "cannot compile $unit.c"
    heap="$heap $work/heap/$unit.o"
done
# ntdll's anonymous memory comes from direct memory (patch 0600).
dmem=""
for unit in pw_wine_dmem pw_wine_sections pw_wine_dmem_ps5; do
    "$sdk/bin/prospero-clang" -std=c11 -O2 -Wall -Wextra -Werror -fPIC \
        -c "$root/wine/ps5/$unit.c" -o "$work/heap/$unit.o" || fail "cannot compile $unit.c"
    dmem="$dmem $work/heap/$unit.o"
done
# nsiproxy.so's if_nameindex and if_freenameindex, which the SDK's libc lacks.
"$sdk/bin/prospero-clang" -std=c11 -O2 -Wall -Wextra -Werror -fPIC \
    -c "$root/wine/ps5/pw_nsiproxy_libc.c" -o "$work/heap/pw_nsiproxy_libc.o" ||
    fail "cannot compile pw_nsiproxy_libc.c"
base="-L$work/ps5lib -lunwind -Wl,--warn-unresolved-symbols"
status=0
: > "$work/make.log"
# LDFLAGS is not a make dependency, so relink the three targets every run.
(cd "$build" && rm -f $TARGETS)
for step in "dlls/ntdll/ntdll.so|$heap $dmem" "dlls/win32u/win32u.so|" "server/wineserver|$heap" \
        "dlls/winevulkan/winevulkan.so|" "dlls/opengl32/opengl32.so|" "dlls/ws2_32/ws2_32.so|" \
        "dlls/crypt32/crypt32.so|" "dlls/dwrite/dwrite.so|" "dlls/winebus.sys/winebus.so|" \
        "dlls/nsiproxy.sys/nsiproxy.so|$work/heap/pw_nsiproxy_libc.o" "dlls/dnsapi/dnsapi.so|" \
        $([ -f "$tls/lib/libgnutls.a" ] && echo "dlls/secur32/secur32.so|") \
        $([ -n "$media_root" ] && echo "dlls/winegstreamer/winegstreamer.so|"); do
    target=${step%%|*}; objects=${step#*|}
    make -C "$build" -k -j"$jobs" LDFLAGS="$objects $base" "$target" \
        >> "$work/make.log" 2>&1 || status=$?
done
# The patched PE modules, built by the PE cross compilers into <work>/pe:
# one make run for both architectures, so modules and the import libraries
# they need build side by side.
rm -rf "$work/pe"
pe_cflags="$cflags -Wa,--debug-prefix-map=$work=/build/prospero-wine"
[ -z "$cc_launcher" ] || pe_cflags="$pe_cflags -Wa,--debug-prefix-map=..=/build/prospero-wine"
[ -z "$media_root" ] || pe_cflags="$pe_cflags -Wa,--debug-prefix-map=$media_root=/build/media"
pe_targets=
for arch in i386 x86_64; do
    mkdir -p "$work/pe/$arch-windows"
    modules="$PE_MODULES"
    [ "$arch" != x86_64 ] || modules="$modules wow64 wow64win amd_ags_x64"
    for module in $modules; do
        file=$module
        case $module in *.*) ;; *) file=$module.dll ;; esac
        pe_targets="$pe_targets dlls/$module/$arch-windows/$file"
    done
done
# shellcheck disable=SC2086
SOURCE_DATE_EPOCH=$pe_epoch make -C "$build" -k -j"$jobs" "i386_CFLAGS=$pe_cflags" "x86_64_CFLAGS=$pe_cflags" \
    $pe_targets >> "$work/make.log" 2>&1 || status=$?
for target in $pe_targets; do
    arch_dir=${target#dlls/*/}
    arch_dir=${arch_dir%%/*}
    [ ! -f "$build/$target" ] || cp "$build/$target" "$work/pe/$arch_dir/"
done

# The PRX link. Each module takes the objects of its ELF link (read back
# from make.log), the shims, and a descriptor naming what its loader
# resolves: the title calls into ntdll, and ntdll's dlsym into win32u.
prx_foundation=${prx_foundation:-$foundation}
tool=$prx_foundation/build/host/ps5-native-tool
pie=$prx_foundation/tooling/native/ps5-pie.ld
prx=$work/prx
rm -rf "$prx"
mkdir -p "$prx/obj" "$prx/sce_module"
if [ ! -x "$tool" ] || [ ! -f "$pie" ]; then
    prx_status="skipped: no built ps5-native-tool in $prx_foundation"
else
    prx_status="skipped: $prx_foundation lacks module exports ($MODULE_EXPORTS_COMMITS)"
    for commit in $MODULE_EXPORTS_COMMITS; do
        if git -C "$prx_foundation" merge-base --is-ancestor "$commit" HEAD 2>/dev/null; then
            prx_status=0
        fi
    done
fi
# The revisions behind the PRXs, for the release's SOURCES.txt
# (tools/package_release.sh): report.json's "sources".
source_prx_foundation=$(git -C "$prx_foundation" rev-parse HEAD 2>/dev/null || true)
source_ps5_mesa= source_ps5_vulkan= source_radv_payload_sdk= source_ps5vk= source_ca_bundle=
link_objects() {
    python3 - "$work/make.log" "$1" <<'PY'
import shlex, sys
text = open(sys.argv[1], errors="replace").read().replace("\\\n", " ")
lines = [line for line in text.splitlines() if f"-o {sys.argv[2]} " in line]
if lines:
    print(" ".join(arg for arg in shlex.split(lines[-1])
                   if arg.endswith(".o") and not arg.startswith("/")))
PY
}
# link_prx NAME TARGET "EXTRA OBJECTS" ["IMPORTED MODULES"] ["EXTRA STUB DIR"];
# TARGET "-" takes only the extra objects (a module that is not one of
# Wine's own targets).
link_prx() {
    name=$1; objects=; stubs=
    for module in ${4:-}; do stubs="$stubs --stub $module"; done
    [ "$2" = - ] || objects=$(link_objects "$2")
    log=$prx/$name.link.log
    [ -n "$objects$3" ] || { echo "no ELF link of $2 in make.log" > "$log"; prx_status=1; return; }
    stubs_dir=${5:-$sdk/target/lib}
    # shellcheck disable=SC2086
    (cd "$build" && "$sdk/bin/prospero-lld" --shared -Bsymbolic -T "$pie" \
        -T "$root/wine/ps5/prx_eh_frame.ld" --eh-frame-hdr -soname "$name.prx" -z defs \
        --warn-unresolved-symbols -L"$work/ps5lib" -o "$prx/$name.shared.elf" $objects $3 ${4:-} \
        "$sdk/target/lib/libunwind.a" --as-needed "$stubs_dir"/*.so) > "$log" 2>&1 &&
    "$tool" link --module --in "$prx/$name.shared.elf" --out "$prx/$name.elf" \
        --stub-dir "$stubs_dir" $stubs --module-sdk 0x02000009 \
        --companion-sdk 0x08050001 --file-name "$name.prx" >> "$log" 2>&1 &&
    "$tool" self --sign --in "$prx/$name.elf" --out "$prx/sce_module/$name.prx" >> "$log" 2>&1 ||
        prx_status=1
}
if [ "$prx_status" = 0 ]; then
    for unit in pw_wine_prx pw_wine_dl pw_wine_dl_libc pw_wine_compat pw_wine_compat_libc \
            pw_wine_threads pw_wine_threads_libc pw_wine_sink pw_wine_cwd pw_wine_cwd_libc; do
        "$sdk/bin/prospero-clang" -std=gnu11 -O2 -Wall -Wextra -Werror -fPIC \
            -c "$root/wine/ps5/$unit.c" -o "$prx/obj/$unit.o" || fail "cannot compile $unit.c"
    done
    # ntdll: the loader, compat, and the title's present and input sink; the
    # thread registry belongs to the server alone.
    shims=""
    for unit in pw_wine_prx pw_wine_dl pw_wine_dl_libc pw_wine_compat pw_wine_compat_libc \
            pw_wine_sink pw_wine_cwd pw_wine_cwd_libc; do
        shims="$shims $prx/obj/$unit.o"
    done
    # A title cannot chdir: ntdll and wineserver each keep their own working
    # directory, and their path calls go through it (wine/ps5/pw_wine_cwd.h).
    cwd_wraps=""
    for name in $(grep -o '__wrap_[a-z_]*' "$root/wine/ps5/pw_wine_cwd_libc.c" | sed 's/^__wrap_//' |
            LC_ALL=C sort -u); do
        cwd_wraps="$cwd_wraps --wrap=$name"
    done
    python3 "$root/tools/gen_prx_descriptor.py" "$prx/obj/ntdll_desc.c" \
        __wine_main pw_wine_dl_adopt dlopen dlsym dlerror \
        pw_wine_heap_stats pw_wine_heap_malloc pw_wine_heap_free \
        pw_wine_set_present_sink pw_wine_post_input pw_wine_sink_stats \
        pw_wine_present pw_wine_next_input pw_wine_input_fd \
        pw_wine_set_pad pw_wine_rumble pw_wine_pad pw_wine_set_rumble pw_wine_set_menu pw_wine_menu pw_wine_pad_changes \
        pw_wine_set_pad_at pw_wine_rumble_at pw_wine_rumble_peak_at pw_wine_pad_at pw_wine_pad_peek pw_wine_set_rumble_at pw_wine_pads_wanted pw_wine_pads_ask pw_wine_pad_notify \
        pw_wine_attach_pad pw_wine_set_attached_pad pw_wine_detach_pad pw_wine_pad_info_at \
        pw_wine_rumble_peak_owned_at pw_wine_set_rumble_scale pw_wine_rumble_scale \
        pw_wine_set_dialog pw_wine_dialog \
        pw_wine_set_pad_extra pw_wine_pad_extra pw_wine_set_pad_extra_at pw_wine_pad_extra_at \
        pw_wine_set_audio_sink pw_wine_audio_available pw_wine_audio_output \
        pw_wine_set_audio_input pw_wine_audio_input_available pw_wine_audio_input_open pw_wine_audio_input_read \
        pw_wine_audio_input_close \
        __wine_virtual_stats __wine_virtual_fault_top __wine_ps5_set_output_sink __wine_ps5_memory_stats pw_cwd_set \
        __wine_ps5_set_segv_hook __wine_ps5_set_segv_unresolved_hook pw_wine_set_display_release pw_wine_release_display \
        pw_wine_set_notify pw_wine_notify pw_wine_set_invite pw_wine_invite_ask pw_wine_invite_answer \
        pw_wine_invite_pending pw_wine_invite_accept __wine_ps5_set_server_connected_hook \
        --optional-from "$build/dlls/ntdll/ntdll.so" --nm "$sdk/bin/prospero-nm" \
        --optional-export __wine_prospero_native_wow64_caps
    python3 "$root/tools/gen_prx_descriptor.py" "$prx/obj/win32u_desc.c" __wine_unix_lib_init
    python3 "$root/tools/gen_prx_descriptor.py" "$prx/obj/wineserver_desc.c" \
        pw_wineserver_connect pw_wine_thread_register pw_wine_thread_unregister pw_wineserver_call_direct pw_wineserver_try_fast_mutex \
        pw_wineserver_section_callbacks \
        pw_wineserver_mutex_backend \
        pw_wineserver_sync_backend \
        pw_wineserver_ptid_limit \
        pw_cwd_share_changes
    python3 "$root/tools/gen_prx_descriptor.py" "$prx/obj/wowprospero_desc.c" __wine_unix_call_funcs
    python3 "$root/tools/gen_prx_descriptor.py" "$prx/obj/wineps5_desc.c" \
        __wine_unix_call_funcs __wine_unix_call_wow64_funcs
    python3 "$root/tools/gen_prx_descriptor.py" "$prx/obj/xinput_desc.c" \
        __wine_unix_call_funcs __wine_unix_call_wow64_funcs
    python3 "$root/tools/gen_prx_descriptor.py" "$prx/obj/winebus_desc.c" \
        __wine_unix_call_funcs __wine_unix_call_wow64_funcs
    python3 "$root/tools/gen_prx_descriptor.py" "$prx/obj/nsiproxy_desc.c" __wine_unix_call_funcs
    python3 "$root/tools/gen_prx_descriptor.py" "$prx/obj/winevulkan_desc.c" \
        __wine_unix_call_funcs __wine_unix_call_wow64_funcs
    python3 "$root/tools/gen_prx_descriptor.py" "$prx/obj/opengl32_desc.c" \
        __wine_unix_call_funcs __wine_unix_call_wow64_funcs
    python3 "$root/tools/gen_prx_descriptor.py" "$prx/obj/ws2_32_desc.c" \
        __wine_unix_call_funcs __wine_unix_call_wow64_funcs
    python3 "$root/tools/gen_prx_descriptor.py" "$prx/obj/crypt32_desc.c" \
        __wine_unix_call_funcs __wine_unix_call_wow64_funcs
    python3 "$root/tools/gen_prx_descriptor.py" "$prx/obj/dwrite_desc.c" \
        __wine_unix_call_funcs __wine_unix_call_wow64_funcs
    python3 "$root/tools/gen_prx_descriptor.py" "$prx/obj/dnsapi_desc.c" \
        __wine_unix_call_funcs __wine_unix_call_wow64_funcs
    if [ -f "$tls/lib/libgnutls.a" ]; then
        python3 "$root/tools/gen_prx_descriptor.py" "$prx/obj/secur32_desc.c" \
            __wine_unix_call_funcs __wine_unix_call_wow64_funcs
        # What schannel_gnutls.c and crypt32's unixlib.c load with dlsym.
        # shellcheck disable=SC2046
        python3 "$root/tools/gen_prx_descriptor.py" "$prx/obj/libgnutls_desc.c" \
            $(grep -ohE 'LOAD_FUNCPTR\(gnutls_[a-z0-9_]+\)' "$tree/dlls/secur32/schannel_gnutls.c" \
                "$tree/dlls/crypt32/unixlib.c" | sed 's/LOAD_FUNCPTR(//; s/)//' | LC_ALL=C sort -u)
    fi
    if [ -n "$media_root" ]; then
        python3 "$root/tools/gen_prx_descriptor.py" "$prx/obj/winegstreamer_desc.c" \
            __wine_unix_call_funcs __wine_unix_call_wow64_funcs
    fi
    python3 "$root/tools/gen_prx_descriptor.py" "$prx/obj/libvulkan_desc.c" \
        vkGetInstanceProcAddr vkGetDeviceProcAddr
    # shellcheck disable=SC2086
    python3 "$root/tools/gen_prx_descriptor.py" "$prx/obj/libfreetype_desc.c" $FREETYPE_EXPORTS
    for unit in ntdll_desc win32u_desc wineserver_desc wowprospero_desc wineps5_desc \
            libfreetype_desc xinput_desc winebus_desc nsiproxy_desc winevulkan_desc opengl32_desc ws2_32_desc crypt32_desc dwrite_desc \
            dnsapi_desc libvulkan_desc $([ -f "$tls/lib/libgnutls.a" ] && echo secur32_desc libgnutls_desc) \
            $([ -n "$media_root" ] && echo winegstreamer_desc); do
        "$sdk/bin/prospero-clang" -std=c11 -O2 -Wall -Wextra -Werror -fPIC -I"$root/wine/ps5" \
            -c "$prx/obj/$unit.c" -o "$prx/obj/$unit.o" || fail "cannot compile $unit.c"
    done
    link_prx ntdll dlls/ntdll/ntdll.so "$heap $dmem $shims $prx/obj/ntdll_desc.o $cwd_wraps"
    link_prx win32u dlls/win32u/win32u.so "$prx/obj/win32u_desc.o" "$prx/ntdll.shared.elf"
    # ntdll loads it with its own dlopen; it has its own heap, needs no
    # dlfcn of its own, and signals threads through the registry ntdll fills.
    link_prx wineserver server/wineserver "$heap $prx/obj/pw_wine_compat.o \
        $prx/obj/pw_wine_compat_libc.o $prx/obj/pw_wine_threads.o \
        $prx/obj/pw_wine_threads_libc.o $prx/obj/wineserver_desc.o \
        $prx/obj/pw_wine_cwd.o $prx/obj/pw_wine_cwd_libc.o $cwd_wraps"
    # The WoW64 CPU backend (wine/wowprospero): its Unix library runs i386
    # code through the IA-32 DBT and imports ntdll's functions like win32u.
    wow=""
    for unit in wine/wowprospero/unix.c src/pw_x86_engine.c src/pw_x86_block.c \
            src/pw_x86_cache.c src/pw_x86_hostexec.c src/pw_x86_reencode.c src/pw_x87.c \
            src/pw_guest_fp.c src/pw_vm.c src/pw_vm_posix.c; do
        object=$prx/obj/wow_$(basename "$unit" .c).o
        "$sdk/bin/prospero-clang" -std=gnu11 -O2 -fPIC -D__WINESRC__ -DWINE_UNIX_LIB -D_REENTRANT \
            -I"$root/wine/wowprospero" -I"$build/include" -I"$tree/include" \
            -I"$root/src" -I"$root/include" -c "$root/$unit" -o "$object" || fail "cannot compile $unit"
        wow="$wow $object"
    done
    # unix.c keeps one __thread pointer, which the PS5 compiler emulates;
    # the payload SDK's own emutls object provides __emutls_get_address.
    (cd "$prx/obj" && "$sdk/bin/llvm-ar" x "$sdk/target/lib/libc.a" emutls.o) ||
        fail "no emutls.o in the payload SDK's libc.a"
    link_prx wowprospero - "$wow $prx/obj/emutls.o $prx/obj/wowprospero_desc.o" "$prx/ntdll.shared.elf"
    link_prx libfreetype - "$ft/obj/*.o $prx/obj/libfreetype_desc.o"
    # The audio driver (wine/wineps5): mmdevapi loads it by name, and it
    # mixes into the title's audio sink, which ntdll exports.
    # mmdevapi's interfaces are IDL; the ELF link built only what ntdll,
    # win32u and the server include.
    make -C "$build" include/audioclient.h include/mmdeviceapi.h include/devicetopology.h \
        include/propsys.h include/propidl.h include/objidl.h include/objidlbase.h \
        include/unknwn.h include/wtypes.h include/oaidl.h >> "$work/make.log" 2>&1 ||
        fail "cannot generate mmdevapi's headers; see $work/make.log"
    audio=""
    for unit in wine/wineps5/unix.c src/pw_audio_mix.c src/pw_audio_capture.c src/pw_audio_endpoints.c; do
        object=$prx/obj/wineps5_$(basename "$unit" .c).o
        "$sdk/bin/prospero-clang" -std=gnu11 -O2 -fPIC -D__WINESRC__ -DWINE_UNIX_LIB -D_REENTRANT \
            -I"$build/include" -I"$tree/include" -I"$tree/dlls/mmdevapi" -I"$root/wine/ps5" \
            -I"$root/src" -I"$root/include" -c "$root/$unit" -o "$object" || fail "cannot compile $unit"
        audio="$audio $object"
    done
    link_prx wineps5 - "$audio $prx/obj/wineps5_desc.o" "$prx/ntdll.shared.elf"
    # xinput's Unix library (patch 0470), which every xinput loads by name:
    # it reads the title's controller through ntdll's dlsym.
    "$sdk/bin/prospero-clang" -std=gnu11 -O2 -Wall -Werror -fPIC -D__WINESRC__ -DWINE_UNIX_LIB \
        -D_REENTRANT -I"$tree/dlls/xinput1_3" -I"$build/include" -I"$tree/include" \
        -c "$tree/dlls/xinput1_3/unixlib.c" -o "$prx/obj/xinput_unixlib.o" ||
        fail "cannot compile xinput's unixlib.c"
    link_prx xinput1_3 - "$prx/obj/xinput_unixlib.o $prx/obj/xinput_desc.o" "$prx/ntdll.shared.elf"
    # winebus's Unix side (patches 0951-0953): its PS5 bus reads the title's
    # controller through ntdll's dlsym, for the HID drivers the game hosts.
    "$sdk/bin/prospero-clang" -std=gnu11 -O2 -Wall -Wextra -Werror -fPIC \
        -c "$root/wine/ps5/input/pw_usb_hid.c" -o "$prx/obj/pw_usb_hid.o" || fail "cannot compile pw_usb_hid.c"
    # A USB Xbox 360 controller's rumble is held as the DualSense's is (patch 1076).
    "$sdk/bin/prospero-clang" -std=gnu11 -O2 -Wall -Wextra -Werror -fPIC \
        -c "$root/native/pw_rumble.c" -o "$prx/obj/pw_rumble.o" || fail "cannot compile pw_rumble.c"
    link_prx winebus dlls/winebus.sys/winebus.so "$prx/obj/winebus_desc.o $prx/obj/pw_usb_hid.o $prx/obj/pw_rumble.o" \
        "$prx/ntdll.shared.elf"
    # nsiproxy's Unix side (patch 1003): the network interface tables iphlpapi
    # reads (GetAdaptersAddresses, GetIfTable), from the driver the game hosts.
    # The SDK's libc has no if_nameindex; pw_nsiproxy_libc builds it from
    # getifaddrs (compiled with the heap above).
    link_prx nsiproxy dlls/nsiproxy.sys/nsiproxy.so "$prx/obj/nsiproxy_desc.o $work/heap/pw_nsiproxy_libc.o" \
        "$prx/ntdll.shared.elf"
    # Wine's Vulkan Unix side: it calls into ntdll and into win32u's Vulkan
    # driver (__wine_get_vulkan_driver).
    link_prx winevulkan dlls/winevulkan/winevulkan.so "$prx/obj/winevulkan_desc.o" \
        "$prx/ntdll.shared.elf $prx/win32u.shared.elf"
    # OpenGL's Unix side, without OpenGL (the console has none): wined3d, which
    # Wine's d3d10.dll imports even over DXVK's d3d10core, needs opengl32 to
    # initialise, and it does so with no driver.
    link_prx opengl32 dlls/opengl32/opengl32.so "$prx/obj/opengl32_desc.o" \
        "$prx/ntdll.shared.elf $prx/win32u.shared.elf"
    # Winsock's Unix side: games import ws2_32 even when they never go online
    # (Warcraft III's does), and it does not initialise without it.
    "$sdk/bin/prospero-clang" -std=c11 -O2 -Wall -Wextra -Werror -fPIC \
        -c "$root/wine/ps5/pw_ws2_32_libc.c" -o "$prx/obj/pw_ws2_32_libc.o" ||
        fail "cannot compile pw_ws2_32_libc.c"
    link_prx ws2_32 dlls/ws2_32/ws2_32.so \
        "$prx/obj/ws2_32_desc.o $prx/obj/pw_ws2_32_libc.o $prx/obj/emutls.o" "$prx/ntdll.shared.elf"
    # CryptoAPI's Unix side: crypt32 does not initialise without it, and
    # FFmpeg's avformat imports crypt32 (LAV Filters, the DirectShow filters
    # Warcraft III's cinematics play through). Without GnuTLS it keeps what a
    # game needs: stores, certificates, hashes; PFX import reports failure.
    link_prx crypt32 dlls/crypt32/crypt32.so "$prx/obj/crypt32_desc.o" "$prx/ntdll.shared.elf"
    # DirectWrite's Unix side, FreeType through libfreetype.prx: without it
    # every glyph measurement a DirectWrite client makes calls through a
    # NULL table, and Chromium (Battle.net's login page) aborts laying out
    # text.
    link_prx dwrite dlls/dwrite/dwrite.so "$prx/obj/dwrite_desc.o" "$prx/ntdll.shared.elf"
    # DNS API's Unix side: without it GetNetworkParams/DnsQueryConfig
    # silently report an empty DNS server list instead of failing, and a
    # title whose own network-init retries forever on that empty list hangs
    # rather than erroring out (Warhawk Revived: stuck on "Initializing
    # network"). Unlike dwrite this degrades instead of faulting, which is
    # why the symptom is a hang and not a crash.
    "$sdk/bin/prospero-clang" -std=c11 -O2 -Wall -Wextra -Werror -fPIC \
        -c "$root/wine/ps5/pw_dnsapi_libc.c" -o "$prx/obj/pw_dnsapi_libc.o" ||
        fail "cannot compile pw_dnsapi_libc.c"
    link_prx dnsapi dlls/dnsapi/dnsapi.so "$prx/obj/dnsapi_desc.o $prx/obj/pw_dnsapi_libc.o $prx/obj/emutls.o" "$prx/ntdll.shared.elf"
    if [ -n "$media_root" ]; then
        media_adapters=$(python3 "$root/tools/build_media_prx_adapters.py" "$sdk" "$prx/media-adapters") ||
            fail "cannot build title-safe media adapters"
        link_prx winegstreamer dlls/winegstreamer/winegstreamer.so \
            "$prx/obj/winegstreamer_desc.o $prx/obj/emutls.o $media_adapters $media_ldlibs" "$prx/ntdll.shared.elf"
        cp "$prx/media-adapters/media-adapters.json" "$prx/media-adapters.json"
        mkdir -p "$prx/licenses/media"
        cp -R "$media_root/licenses/." "$prx/licenses/media/"
        cp "$work/media-flags.json" "$prx/media-flags.json"
    fi
    if [ -f "$tls/lib/libgnutls.a" ]; then
        # GnuTLS itself, with nettle: the descriptor's exports pull what
        # schannel and crypt32 dlsym from the archives, and the rest follows.
        "$sdk/bin/prospero-clang" -std=c11 -O2 -Wall -Wextra -Werror -fPIC \
            -c "$root/wine/ps5/pw_gnutls_libc.c" -o "$prx/obj/pw_gnutls_libc.o" ||
            fail "cannot compile GnuTLS libc shims"
        (cd "$prx/obj" && "$sdk/bin/llvm-ar" x "$sdk/target/lib/libc.a" emutls.o) ||
            fail "no emutls.o in the payload SDK's libc.a"
        link_prx libgnutls - "$prx/obj/libgnutls_desc.o $prx/obj/pw_gnutls_libc.o $prx/obj/emutls.o $tls/lib/libgnutls.a $tls/lib/libhogweed.a $tls/lib/libnettle.a"
        # schannel's Unix side, which dlopens libgnutls.so (libgnutls.prx).
        link_prx secur32 dlls/secur32/secur32.so "$prx/obj/secur32_desc.o" "$prx/ntdll.shared.elf"
        # The root certificates crypt32 reads from beside the runtime (0878):
        # the bundle build_tls_ps5.sh pinned, unless PROSPERO_CA_BUNDLE names
        # another; its SHA-256 goes to report.json so SOURCES.txt can say
        # which. Schannel without trust would be a broken release.
        [ -f "$ca_bundle" ] ||
            fail "no root certificate bundle at $ca_bundle; run tools/build_tls_ps5.sh again or set PROSPERO_CA_BUNDLE"
        cp "$ca_bundle" "$prx/ca-certificates.crt"
        source_ca_bundle=$(sha256sum "$prx/ca-certificates.crt" | cut -c1-64)
        # The licence texts of what libgnutls.prx links, staged by
        # build_tls_ps5.sh, for tools/package_release.sh.
        [ -d "$tls/licenses/gnutls" ] && [ -d "$tls/licenses/nettle" ] ||
            fail "no licence texts under $tls/licenses; run tools/build_tls_ps5.sh again"
        mkdir -p "$prx/licenses"
        cp -R "$tls/licenses/." "$prx/licenses/"
    fi
    # The Vulkan driver itself, from ps5vk's SDK: only what its two entry
    # points reach, since the archive repeats a member. Its import facades
    # join the SDK's stubs.
    if [ -n "$ps5vk_sdk" ] && [ -f "$ps5vk_sdk/lib/libps5vk.a" ]; then
        mkdir -p "$prx/vkstubs"
        cp "$sdk"/target/lib/*.so "$ps5vk_sdk"/lib/libSceAgc*.so "$prx/vkstubs/"
        "$sdk/bin/prospero-clang" -std=c11 -O2 -Wall -Wextra -Werror -fPIC \
            -c "$root/wine/ps5/pw_vulkan_libc.c" -o "$prx/obj/pw_vulkan_libc.o" ||
            fail "cannot compile pw_vulkan_libc.c"
        link_prx libvulkan - "-S -u vkGetInstanceProcAddr -u vkGetDeviceProcAddr \
            $prx/obj/libvulkan_desc.o $prx/obj/pw_vulkan_libc.o $prx/obj/emutls.o \
            $ps5vk_sdk/lib/libps5vk.a $ps5vk_sdk/lib/libpsbc.a $sdk/target/lib/libc++.a \
            $sdk/target/lib/libc++abi.a" "" "$prx/vkstubs"
        vulkan_status="libvulkan.prx from $ps5vk_sdk"
        source_ps5vk=$(sha256sum "$ps5vk_sdk/lib/libps5vk.a" | cut -c1-64)
    elif [ -n "$radv" ]; then
        # RADV, from a PS5_Vulkan checkout's release archive and its own link
        # recipe (tools/link_radv_prx.sh).
        if revision=$(bash "$root/tools/link_radv_prx.sh" "$radv" "$prx" "$tool" "$pie"); then
            vulkan_status="libvulkan.prx from RADV, PS5_Mesa $revision"
            source_ps5_mesa=$revision
            source_ps5_vulkan=$(git -C "$radv" rev-parse HEAD 2>/dev/null || true)
            source_radv_payload_sdk=$(cat "$radv/.deps/native/ps5-payload-sdk/.ps5-sdk-revision" \
                2>/dev/null || true)
        else
            prx_status=1
            vulkan_status="RADV link failed (see $prx/libvulkan.link.log)"
        fi
    else
        vulkan_status="skipped: no --ps5vk-sdk with lib/libps5vk.a, and no --radv"
    fi
    echo "vulkan: $vulkan_status"
    # Wine's own fonts, staged under share/wine/fonts beside the runtime.
    mkdir -p "$prx/fonts"
    cp "$tree"/fonts/*.ttf "$prx/fonts/"
fi

if PW_SOURCE_PRX_FOUNDATION=${source_prx_foundation:-} PW_SOURCE_PS5_MESA=${source_ps5_mesa:-} \
    PW_SOURCE_PS5_VULKAN=${source_ps5_vulkan:-} PW_SOURCE_RADV_PAYLOAD_SDK=${source_radv_payload_sdk:-} \
    PW_SOURCE_PS5VK=${source_ps5vk:-} PW_SOURCE_CA_BUNDLE=${source_ca_bundle:-} \
    python3 - "$build" "$work/make.log" "$work/report.json" "$sdk" "$WINE_COMMIT" "$prx" "$prx_status" \
    $ordered <<'PY'
import hashlib, json, os, re, shutil, subprocess, sys
from pathlib import Path
build, log, report, sdk, commit, prx, prx_status = sys.argv[1:8]
patches = sys.argv[8:]
text = Path(log).read_text(errors="replace")
owners = {"dlls/ntdll/": "dlls/ntdll/ntdll.so", "dlls/win32u/": "dlls/win32u/win32u.so",
          "server/": "server/wineserver", "dlls/winevulkan/": "dlls/winevulkan/winevulkan.so",
          "dlls/opengl32/": "dlls/opengl32/opengl32.so", "dlls/ws2_32/": "dlls/ws2_32/ws2_32.so",
          "dlls/crypt32/": "dlls/crypt32/crypt32.so", "dlls/dwrite/": "dlls/dwrite/dwrite.so",
          "dlls/secur32/": "dlls/secur32/secur32.so", "dlls/nsiproxy.sys/": "dlls/nsiproxy.sys/nsiproxy.so",
          "dlls/winegstreamer/": "dlls/winegstreamer/winegstreamer.so", "dlls/dnsapi/": "dlls/dnsapi/dnsapi.so"}
unresolved = {target: set() for target in owners.values()}
# lld prints each unresolved symbol, then ">>> referenced by" lines whose
# continuation names the object ("dir/file.o:(function)"); the object's
# directory names the target whose link reported it.
symbol = None
for line in text.splitlines():
    match = re.search(r"undefined symbol: (\S+)", line)
    if match:
        symbol = match.group(1)
        continue
    match = re.search(r">>>\s+(\S+\.o):", line)
    if match and symbol:
        for prefix, target in owners.items():
            if match.group(1).startswith(prefix):
                unresolved[target].add(symbol)
readelf = shutil.which("llvm-readelf-18") or shutil.which("llvm-readelf") or f"{sdk}/bin/llvm-readelf"
result = {"schema": 1, "wine_commit": commit, "patches": patches, "targets": {}}
for target in owners.values():
    path = Path(build) / target
    entry = {"built": path.is_file(), "unresolved": sorted(unresolved[target])}
    if path.is_file():
        data = path.read_bytes()
        entry.update(bytes=len(data), sha256=hashlib.sha256(data).hexdigest())
        dynamic = subprocess.run([readelf, "-d", str(path)], capture_output=True, text=True).stdout
        entry["needed"] = re.findall(r"Shared library: \[([^\]]+)\]", dynamic)
        symbols = subprocess.run([f"{sdk}/bin/llvm-nm", "-D", str(path)],
                                 capture_output=True, text=True).stdout.split("\n")
        kinds = {line.split()[-2] for line in symbols
                 if line.split() and line.split()[-1] == "malloc" and len(line.split()) >= 2}
        entry["malloc"] = "defines" if kinds & {"T", "t"} else "imports" if "U" in kinds else "absent"
    result["targets"][target] = entry
result["errors"] = sorted(set(re.findall(r"error: (.+)", text)))
# Per PRX: what the stub link left unresolved, the tool's refusals, the
# modules it imports from, and its data imports, since a data import
# between application PRXs faults on the console (measured, FW 12.02).
result["prx"] = {"status": prx_status, "modules": {}}
def exports(library, directory=f"{sdk}/target/lib"):
    listing = subprocess.run([f"{sdk}/bin/llvm-nm", "-D", "--defined-only", f"{directory}/{library}"],
                             capture_output=True, text=True).stdout
    return {line.split()[-1].split("@")[0] for line in listing.splitlines() if line.split()}
title_exports = exports("libkernel.so") | exports("libSceLibcInternal.so")
webkit_exports = exports("libkernel_web.so") | exports("libScePosixForWebKit.so")
objdump = shutil.which("llvm-objdump-18") or shutil.which("llvm-objdump") or f"{sdk}/bin/llvm-objdump"
SYSCALL_ALLOWED = {"__wine_syscall_dispatcher", "__wine_unix_call_dispatcher"}
ntdll_exports = exports("ntdll.shared.elf", prx) if (Path(prx) / "ntdll.shared.elf").is_file() else set()
for name in ("ntdll", "win32u", "wineserver", "wowprospero", "wineps5", "libfreetype", "xinput1_3", "winebus", "nsiproxy",
             "winevulkan", "opengl32", "ws2_32", "crypt32", "dwrite", "dnsapi", "libvulkan", "secur32", "libgnutls", "winegstreamer") if not prx_status.startswith("skipped") else ():
    module = Path(prx) / "sce_module" / f"{name}.prx"
    link_log = Path(prx) / f"{name}.link.log"
    if name in ("libvulkan", "secur32", "libgnutls", "winegstreamer") and not link_log.is_file():
        continue    # neither a ps5vk SDK nor RADV given; no GnuTLS built
    link_text = link_log.read_text(errors="replace") if link_log.is_file() else ""
    entry = {"built": module.is_file(),
             "unresolved": sorted(set(re.findall(r"undefined symbol: (\S+)", link_text))),
             "errors": sorted(set(re.findall(r"error: (.+)", link_text)))}
    shared = Path(prx) / f"{name}.shared.elf"
    if shared.is_file():
        dynamic = subprocess.run([readelf, "-d", str(shared)], capture_output=True, text=True).stdout
        entry["needed"] = re.findall(r"Shared library: \[([^\]]+)\]", dynamic)
        symbols = subprocess.run([readelf, "--dyn-syms", "-W", str(shared)],
                                 capture_output=True, text=True).stdout
        entry["data_imports"] = sorted({fields[7] for fields in (line.split() for line in symbols.splitlines())
                                        if len(fields) >= 8 and fields[3] == "OBJECT" and fields[6] == "UND"})
        # A game title does not get libkernel_sys: imports only it exports
        # stay 0 and a call to one jumps to 0 (measured, FW 12.02).
        imports = {fields[7].split("@")[0] for fields in (line.split() for line in symbols.splitlines())
                   if len(fields) >= 8 and fields[6] == "UND"}
        provided = title_exports | (ntdll_exports if name in ("win32u", "wowprospero", "wineps5",
                                                              "xinput1_3", "winebus", "nsiproxy", "winevulkan", "opengl32", "ws2_32",
                                                              "crypt32", "dwrite", "dnsapi", "secur32", "winegstreamer") else set())
        entry["title_unbound"] = sorted((imports & exports("libkernel_sys.so")) - provided)
        # Nor does it get the WebKit process's libraries: ws2_32's getaddrinfo,
        # bound to libScePosixForWebKit, jumped to 0 in GTA IV (measured).
        entry["webkit_unbound"] = sorted((imports & webkit_exports) - provided)
        # The kernel kills a title that executes a syscall instruction outside
        # libkernel (measured: SYSTEM_ILLEGAL_FUNCTION_CALL). Wine's dispatchers
        # keep one on the FS-base restore path, which patch 0500 never takes.
        listing = subprocess.run([objdump, "-d", "--no-show-raw-insn", str(shared)],
                                 capture_output=True, text=True).stdout
        function, found = None, set()
        for line in listing.splitlines():
            match = re.match(r"[0-9a-f]+ <(.+)>:$", line)
            if match:
                function = match.group(1)
            elif re.search(r"\tsyscall\b", line) and function not in SYSCALL_ALLOWED:
                found.add(function)
        entry["raw_syscalls"] = sorted(found)
    if module.is_file():
        data = module.read_bytes()
        entry.update(bytes=len(data), sha256=hashlib.sha256(data).hexdigest())
    result["prx"]["modules"][name] = entry
# The patched PE modules, beside the PRXs.
result["pe"] = {str(path.relative_to(Path(prx).parent / "pe")): hashlib.sha256(path.read_bytes()).hexdigest()
                for path in sorted((Path(prx).parent / "pe").glob("*-windows/*.dll"))}
# Commits of the PRX foundation, PS5_Mesa, PS5_Vulkan, the payload SDK RADV
# was linked with; SHA-256 of the ps5vk archive and of the root certificate
# bundle staged for crypt32. Null when not linked or not recorded.
result["sources"] = {key: os.environ.get(f"PW_SOURCE_{key.upper()}") or None
                     for key in ("prx_foundation", "ps5_mesa", "ps5_vulkan", "radv_payload_sdk", "ps5vk", "ca_bundle")}
Path(report).write_text(json.dumps(result, indent=2) + "\n")
for target, entry in result["targets"].items():
    print(f"{target}: built={entry['built']} malloc={entry.get('malloc', '-')} "
          f"unresolved={','.join(entry['unresolved']) or 'none'}")
if prx_status.startswith("skipped"):
    print(f"prx: {prx_status}")
for name, entry in result["prx"]["modules"].items():
    print(f"{name}.prx: built={entry['built']} needed={','.join(entry.get('needed', [])) or '-'} "
          f"unresolved={','.join(entry['unresolved']) or 'none'} "
          f"data_imports={','.join(entry.get('data_imports', [])) or 'none'}")
    for error in entry["errors"]:
        print(f"  error: {error}")
    if entry.get("title_unbound"):
        print(f"  unbound in a title (libkernel_sys only): {','.join(entry['title_unbound'])}")
    if entry.get("webkit_unbound"):
        print(f"  WARNING: unbound in a title (WebKit libraries only): {','.join(entry['webkit_unbound'])}")
    if entry.get("raw_syscalls"):
        print(f"  raw syscall instructions (fatal in a title): {','.join(entry['raw_syscalls'])}")
print(f"pe: {', '.join(result['pe']) or 'none'}")
modules = result["prx"]["modules"].values()
sys.exit(3 if any(e.get("title_unbound") for e in modules) else
         4 if any(e.get("raw_syscalls") for e in modules) else 0)
PY
then title_status=0; else title_status=$?; fi
[ "$status" -eq 0 ] || fail "build failed; see $work/make.log"
[ "$title_status" -ne 3 ] || fail "PRX imports only libkernel_sys exports, which a title does not get"
# A warning until the working-directory shim stops issuing raw syscalls.
[ "$title_status" -ne 4 ] ||
    echo "build_wine_ps5: WARNING: PRX executes raw syscalls, which kill a title" >&2
[ "$prx_status" != 1 ] || fail "PRX link failed; see $prx/*.link.log"
[ "$title_status" -eq 0 ] || [ "$title_status" -eq 4 ] || fail "report failed (status $title_status)"
# Only a complete build gets an input key: one whose PRX link was skipped
# lacks the modules a reuse would look for.
if [ -n "$input_key" ] && [ "$prx_status" = 0 ]; then
    printf '%s\n' "$material" > "$work/input-key.txt"
    printf '%s\n' "$input_key" > "$work/input-key"
    echo "input key: $input_key"
elif [ -n "$input_key" ]; then
    echo "input key: none (PRX link $prx_status)"
else
    echo "input key: none ($root has uncommitted changes)"
fi
echo "report: $work/report.json"
