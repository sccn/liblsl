#!/bin/bash
# Fail if a shared liblsl exports anything but the lsl_* C API (see cmake/lsl_exports.map).
#   scripts/check_exports.sh NM LIBRARY
set -euo pipefail
others=$("$1" -D --defined-only "$2" | awk '$2 ~ /^[TWDBVRiu]$/ && $3 !~ /^lsl_/ {print $3}')
if [ -n "$others" ]; then
	echo "::error::$2 exports non-lsl_ symbols:"; echo "$others" | head -20; exit 1
fi
echo "$2 exports only lsl_* ($("$1" -D --defined-only "$2" | grep -c ' lsl_') symbols)"
