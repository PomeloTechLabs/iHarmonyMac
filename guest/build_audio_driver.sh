#!/usr/bin/env bash
# SPDX-License-Identifier: GPL-3.0-or-later
# Run under Arch from build/macos-container with this repository as argument.
set -euo pipefail
src=${1:?path to this repository}/guest/audio
out="$PWD/guest-audio/MineAudio.driver/Contents"
mkdir -p "$out/MacOS"
check_source() {
    local digest
    digest=$(sed 's/\r$//' "$src/$1" | sha256sum)
    [[ ${digest%% *} == "$2" ]] || { echo "Unexpected input $1" >&2; exit 1; }
}
check_source idroid_audio.c 3f763c962614611d2c163a47a4266d59f3457734cddd9a750a017c8c76e69697
check_source Info.plist 9edbe8de36a8a7054b002aac38200d50d8949d4887824ba7a7a4b3cc2f569dfd
case ${MINE_AUDIO_CLOCK:-continuous} in
  reference) input="$src/idroid_audio.c" ;;
  continuous)
    # A virtual device has no hardware interrupts. Use host time even when
    # no client is doing IO, and never advance the clock by callback count.
    input="$PWD/guest-audio/idroid_audio.c"
    sed 's/\r$//' "$src/idroid_audio.c" > "$input"
    patch --batch --fuzz=0 "$input" < "$(dirname "$0")/audio_clock.patch" ;;
  *) echo 'Expected MINE_AUDIO_CLOCK=reference or continuous' >&2; exit 2 ;;
esac
if [[ ${MINE_AUDIO_DIAGNOSTICS:-0} == 1 ]]; then
    [[ ${MINE_AUDIO_CLOCK:-continuous} == continuous ]] || exit 2
    # Keep the opt-in probe separate from the packaged driver.
    out="$PWD/guest-audio/diagnostic/MineAudio.driver/Contents"
    mkdir -p "$out/MacOS"
    patch --batch --fuzz=0 "$input" < "$(dirname "$0")/audio_mix_probe.patch"
fi
# Keep the pinned iDroid reference intact. Apply the desktop controls
# to the staged driver only, after the optional mix probe.
if [[ ${MINE_AUDIO_CLOCK:-continuous} == continuous ]]; then
    patch --batch --fuzz=0 "$input" < "$src/output_controls.patch"
fi
clang --target=arm64e-apple-macos15 -isysroot "$PWD/macos-sdk/MacOSX26.1.sdk" \
    -O2 -Wall -Wno-unused-parameter -fuse-ld=lld --ld-path="$PWD/../macos-linker/lld23/bin/ld64.lld" \
    -I"$(dirname "$0")" -bundle -framework CoreFoundation -framework CoreAudio "$input" -o "$out/MacOS/MineAudio"
python3 -B - "$src/Info.plist" "$out" <<'PY'
import pathlib, plistlib, subprocess, sys
out = pathlib.Path(sys.argv[2])
info = plistlib.loads(pathlib.Path(sys.argv[1]).read_bytes())
del info['MinimumOSVersion']
info.update(CFBundleExecutable='MineAudio', CFBundleName='MineAudio',
            CFBundleIdentifier='com.pomelotech.mine.audio', CFBundleSupportedPlatforms=['MacOSX'],
            LSMinimumSystemVersion='15.0')
exports = subprocess.check_output(['llvm-nm', '--defined-only', '--extern-only', '--just-symbol-name',
                                   out/'MacOS/MineAudio'],text=True).splitlines()
if any('_'+function not in exports for function in info['CFPlugInFactories'].values()):
    raise SystemExit("Missing driver factory")
(out/'Info.plist').write_bytes(plistlib.dumps(info))
PY
file "$out/MacOS/MineAudio"
sha256sum "$out/Info.plist" "$out/MacOS/MineAudio"
