#!/bin/bash
# Collect everything needed to debug TBICMBridge after a boot / hot-plug / sleep test.
#   tools/collect.sh [output-folder]      (default: ./tbx-report-<date>)
# The report contains hardware identifiers (controller UID, device UUIDs, Domain UUID) and your
# boot-args. Look through it before attaching it to a public issue.
OUT=${1:-./tbx-report-$(date +%Y%m%d-%H%M%S)}
mkdir -p "$OUT"
sw_vers > "$OUT/sw_vers.txt"
nvram boot-args > "$OUT/boot-args.txt" 2>&1
kmutil showloaded --list-only 2>/dev/null | grep -i -E 'thunder|lilu|TBICM' > "$OUT/kexts.txt"
ioreg -lw0 -r -c IOThunderboltController > "$OUT/ioreg_tbctl.txt"
ioreg -a -r -c IOThunderboltController > "$OUT/ioreg_tbctl.plist"
ioreg -lw0 -r -n RP05 > "$OUT/ioreg_rp05.txt"
system_profiler SPThunderboltDataType -detailLevel full > "$OUT/sp_thunderbolt.txt" 2>&1
ioreg -lw0 -r -c IOThunderboltSwitch > "$OUT/ioreg_switches.txt"
ioreg -lw0 -r -c AppleThunderboltHAL | grep -E '"Statistics"' > "$OUT/hal_stats.txt"
ioreg -lw0 -r -c IOThunderboltController -d 1 | grep -a -E '^\s*\|?\s*"Generation"' > "$OUT/apple_generation.txt"
log show --last boot --style compact --predicate 'eventMessage CONTAINS "tbx" OR sender == "IOThunderboltFamily" OR sender == "AppleThunderboltNHI" OR eventMessage CONTAINS "TBICMBridge"' > "$OUT/log.txt" 2>&1
python3 "$(dirname "$0")/tbxtrace.py" "$OUT/ioreg_tbctl.plist" > "$OUT/trace.txt" 2>&1
pmset -g log | grep -E 'Sleep|Wake' | tail -40 > "$OUT/pmset.txt"
echo "collected into $OUT"
