#!/usr/bin/env bash
# Run on Linux. The optional argument is a separate Windows DevEco checkout.
set -euo pipefail
cd "$(dirname "$0")/.."
: "${OHOS_NATIVE_SDK:?Set OHOS_NATIVE_SDK to the native SDK directory}"
mkdir -p build/restore
bash gpu/build-ohos.sh
bash guest/build.sh
bash gpu/build-guest.sh
bash tools/macos/build_restore_library.sh "$OHOS_NATIVE_SDK" "$PWD" "$PWD/build/restore"
python3 -B tools/macos/install_runtime.py --to "${1:-$PWD}"
