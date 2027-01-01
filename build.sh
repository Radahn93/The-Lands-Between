#!/bin/bash
#
# Build TBICMBridge.kext with Xcode's clang (no Xcode project needed).
#
#   ./build.sh            release build into ./build/TBICMBridge.kext
#   ./build.sh debug      adds -DDEBUG (Lilu DBGLOG enabled)
#   DEPS_DIR=... BUILD_DIR=... ./build.sh   use other dependency / output folders
#
# Needs (fetched once into ./deps, ~20 MB, from github.com/acidanthera):
#   MacKernelSDK  - kernel headers + libkmod for x86_64
#   Lilu          - plugin headers + plugin_start.cpp (tag below should match the Lilu.kext in EFI)
#
set -euo pipefail
cd "$(dirname "$0")"

PRODUCT=TBICMBridge
BUNDLE_ID=org.tbx.TBICMBridge
VERSION=0.4.0
LILU_TAG=${LILU_TAG:-1.7.2}
CONFIG=${1:-release}

ROOT=$(pwd)
DEPS=${DEPS_DIR:-$ROOT/deps}          # override to reuse an existing Lilu / MacKernelSDK checkout
OUT=${BUILD_DIR:-$ROOT/build}
OBJ=$OUT/obj
SRC=$ROOT/$PRODUCT

mkdir -p "$DEPS" "$OBJ"

if [ ! -d "$DEPS/MacKernelSDK/Headers" ]; then
  git clone --depth 1 https://github.com/acidanthera/MacKernelSDK.git "$DEPS/MacKernelSDK"
fi
if [ ! -d "$DEPS/Lilu" ]; then
  git clone --depth 1 --branch "$LILU_TAG" https://github.com/acidanthera/Lilu.git "$DEPS/Lilu" \
    || git clone --depth 1 https://github.com/acidanthera/Lilu.git "$DEPS/Lilu"
fi

SDK=$DEPS/MacKernelSDK
LILU_API=$(find "$DEPS/Lilu" -name kern_api.hpp -path '*/Headers/*' | head -1)
[ -n "$LILU_API" ] || { echo "Lilu headers not found"; exit 1; }
LILU_INC=$(dirname "$(dirname "$LILU_API")")          # .../Lilu  (contains Headers/ and Library/)
PLUGIN_START=$(find "$LILU_INC" -name plugin_start.cpp | head -1)
[ -n "$PLUGIN_START" ] || { echo "plugin_start.cpp not found"; exit 1; }

START_SYM=$(grep -o 'ADDPR(kern_start)' "$PLUGIN_START" >/dev/null && echo "${PRODUCT}_kern_start" || echo kern_start)
STOP_SYM=$(grep -o 'ADDPR(kern_stop)' "$PLUGIN_START" >/dev/null && echo "${PRODUCT}_kern_stop" || echo kern_stop)

CXX="xcrun -sdk macosx clang++"
CC="xcrun -sdk macosx clang"

COMMON=(
  -arch x86_64 -mmacosx-version-min=10.15
  -mkernel -fapple-kext -nostdinc -fno-builtin -fno-common -fno-stack-protector
  -fno-exceptions -fno-rtti -fno-sanitize=vptr
  -O2 -g -Wall -Wno-unused-parameter -Wno-missing-braces -Wno-c++11-narrowing
  -DKERNEL -DKERNEL_PRIVATE -DDRIVER_PRIVATE -DAPPLE -DNeXT
  -DPRODUCT_NAME=$PRODUCT -DMODULE_VERSION=$VERSION -DLILU_KEXTPATCH_SUPPORT=1
  -isystem "$SDK/Headers"
  -I "$LILU_INC" -I "$SRC"
)
[ "$CONFIG" = debug ] && COMMON+=(-DDEBUG=1)

echo "== compile ($CONFIG), Lilu headers: $LILU_INC"
for f in "$SRC"/kern_tbx.cpp "$SRC"/tbx_xlate.cpp "$SRC"/tbx_icm.cpp "$SRC"/tbx_bridge.cpp "$SRC"/tbx_rtpc.cpp "$SRC"/tbx_power.cpp "$PLUGIN_START"; do
  $CXX -x c++ -std=c++17 "${COMMON[@]}" -c "$f" -o "$OBJ/$(basename "$f" .cpp).o"
done

cat > "$OBJ/${PRODUCT}_info.c" <<EOF
#include <mach/mach_types.h>
extern kern_return_t _start(kmod_info_t *, void *);
extern kern_return_t _stop(kmod_info_t *, void *);
extern kern_return_t ${START_SYM}(kmod_info_t *, void *);
extern kern_return_t ${STOP_SYM}(kmod_info_t *, void *);
__attribute__((visibility("default"))) KMOD_EXPLICIT_DECL(${BUNDLE_ID}, "${VERSION}", _start, _stop)
__private_extern__ kmod_start_func_t *_realmain = ${START_SYM};
__private_extern__ kmod_stop_func_t *_antimain = ${STOP_SYM};
__private_extern__ int _kext_apple_cc = __APPLE_CC__;
EOF
$CC -x c -std=gnu11 "${COMMON[@]}" -c "$OBJ/${PRODUCT}_info.c" -o "$OBJ/${PRODUCT}_info.o"

echo "== link"
CC_KEXT=$($CC -print-resource-dir)/lib/darwin/libclang_rt.cc_kext.a
LINK_EXTRA=()
[ -f "$CC_KEXT" ] && LINK_EXTRA+=("$CC_KEXT")
$CXX -arch x86_64 -mmacosx-version-min=10.15 -nostdlib -Xlinker -kext \
  -L "$SDK/Library/x86_64" -lkmodc++ -lkmod "${LINK_EXTRA[@]}" \
  "$OBJ"/*.o -o "$OBJ/$PRODUCT"

echo "== package"
KEXT=$OUT/$PRODUCT.kext
rm -rf "$KEXT"
mkdir -p "$KEXT/Contents/MacOS"
cp "$OBJ/$PRODUCT" "$KEXT/Contents/MacOS/$PRODUCT"
sed "s/__VERSION__/$VERSION/g" "$SRC/Info.plist" > "$KEXT/Contents/Info.plist"
plutil -lint "$KEXT/Contents/Info.plist"

echo "== checks"
file "$KEXT/Contents/MacOS/$PRODUCT"
otool -hv "$KEXT/Contents/MacOS/$PRODUCT" | tail -1
nm -m "$KEXT/Contents/MacOS/$PRODUCT" | grep -E "_kmod_info|${START_SYM}" || { echo "kmod entry missing"; exit 1; }
echo "undefined symbols (must come from Lilu / kernel KPIs / IOPCIFamily):"
nm -u "$KEXT/Contents/MacOS/$PRODUCT" | sed 's/^/  /'
echo "Info.plist version rules (XNU refuses the kext if these fail):"
/usr/bin/python3 - "$KEXT/Contents/Info.plist" <<'PYEOF' || exit 1
import plistlib, re, sys
raw = open(sys.argv[1], "rb").read()
if b"__VERSION__" in raw:
    sys.exit("  placeholder __VERSION__ left in Info.plist")
d = plistlib.loads(raw)
v = lambda s: tuple(int(x or 0) for x in re.match(r"^(\d+)(?:\.(\d+))?(?:\.(\d+))?", s).groups())
cur, compat = d["CFBundleVersion"], d["OSBundleCompatibleVersion"]
if v(compat) > v(cur):
    sys.exit(f"  OSBundleCompatibleVersion {compat} > CFBundleVersion {cur}")
print(f"  CFBundleVersion {cur}, OSBundleCompatibleVersion {compat}: ok")
PYEOF
echo "OK -> $KEXT"
