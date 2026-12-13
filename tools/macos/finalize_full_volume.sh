#!/bin/sh
# Run from the app files directory after extracting all four parts.
set -eu
cd macos-full-import

for component in system os app data; do
    test "$(head -n 1 ".hsl-links.$component")" = HSLLINK1
    test -f ".iharmony-executables.$component"
    test -s ".macos-modes.$component"
done
test -s usr/lib/dyld
test -s sbin/launchd
test -s System/Volumes/Preboot/Cryptexes/OS/System/Library/dyld/dyld_shared_cache_arm64e
test -d System/Volumes/Preboot/Cryptexes/App/System/Applications/Safari.app
test -s System/Volumes/Data/private/var/db/DarwinDirectory/local/recordStore.data

rm -f .full-import-ready .full-metadata-restored
{
    printf 'HSLLINK1\n'
    for component in system os app data; do
        tail -c +10 ".hsl-links.$component"
    done
} > .hsl-links
sort -u .iharmony-executables.system .iharmony-executables.os \
    .iharmony-executables.app .iharmony-executables.data > .iharmony-executables
# The extraction shell can mask archived modes. Keep the source modes for the
# native app to apply after restoring virtual links and executable bits.
cat .macos-modes.system .macos-modes.os .macos-modes.app .macos-modes.data > .macos-modes
grep -qx 'usr/lib/dyld' .iharmony-executables
grep -qx 'sbin/launchd' .iharmony-executables
: > .full-import-ready
