#!/bin/bash
# User-space checks. ./run.sh tests this copy; ./run.sh <dir with tbx.hpp> tests another source folder.
set -euo pipefail
HERE=$(cd "$(dirname "$0")" && pwd)
SRC=$(cd "${1:-$HERE/../TBICMBridge}" && pwd)
OUT=$(mktemp -d); trap 'rm -rf "$OUT"' EXIT
for h in Headers/kern_api.hpp Headers/kern_util.hpp Headers/kern_patcher.hpp IOKit/IOLib.h IOKit/IOService.h \
         IOKit/IOMemoryDescriptor.h IOKit/IOBufferMemoryDescriptor.h IOKit/IOLocks.h IOKit/pci/IOPCIDevice.h IOKit/IOMessage.h IOKit/pwr_mgt/RootDomain.h \
         kern/thread_call.h kern/clock.h libkern/libkern.h \
         libkern/c++/OSDictionary.h libkern/c++/OSNumber.h libkern/c++/OSString.h libkern/c++/OSData.h libkern/c++/OSArray.h; do
  mkdir -p "$OUT/$(dirname "$h")"; echo '#include "stub.h"' > "$OUT/$h"
done
# Xcode 26.3's AddressSanitizer runtime aborts at launch on macOS 26.7.5, even for an empty program.
# Probe it; without it use UBSan plus Guard Malloc (heap overruns only) and say so.
SAN=address,undefined; GUARD=()
echo 'int main() { return 0; }' > "$OUT/probe.cpp"
clang++ -fsanitize=address "$OUT/probe.cpp" -o "$OUT/probe"
if ! bash -c '"$0"' "$OUT/probe" > /dev/null 2>&1; then
  SAN=undefined; GUARD=(env DYLD_INSERT_LIBRARIES=/usr/lib/libgmalloc.dylib MALLOC_LOG_FILE=/dev/null)
  echo "note: AddressSanitizer does not start on this macOS: using UBSan + Guard Malloc"
fi
clang++ -std=c++17 -O1 -g -fsanitize=$SAN -fno-sanitize-recover=undefined -Wno-unused \
  -I"$OUT" -I"$HERE" -I"$SRC" "$HERE/tests.cpp" "$SRC/tbx_xlate.cpp" "$SRC/tbx_icm.cpp" "$SRC/tbx_bridge.cpp" "$SRC/tbx_rtpc.cpp" "$SRC/tbx_power.cpp" -o "$OUT/tests"
${GUARD[@]+"${GUARD[@]}"} "$OUT/tests"
