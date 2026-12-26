#!/usr/bin/env bash
# Builds and runs ci/consumer against an installed MafiaNet, the way a downstream project uses it:
#   ci/consumer/check.sh <install-prefix>
# - shared (MafiaNet::MafiaNet): needs no libsodium development files;
# - static (MafiaNet::MafiaNetStatic): links libsodium itself;
# - Unix: static, with libsodium only through vcpkg's unofficial-sodium package (no alias);
# - Linux: static, without pkg-config, which Findsodium.cmake must not require.
# On Windows (Git Bash) libsodium comes from vcpkg's x64-windows-static-md triplet: MafiaNet.dll
# carries it, so only the static consumer is given the vcpkg prefix.
set -euo pipefail

if [ "${RUNNER_OS:-}" = "Windows" ] || [ "${OS:-}" = "Windows_NT" ]; then
	windows=1
	root=$(cd "$(dirname "$0")/../.." && pwd -W)
	prefix=$(cd "$1" && pwd -W)
	vcpkg="$(cygpath -m "$VCPKG_INSTALLATION_ROOT")/installed/x64-windows-static-md"
	export PATH="$(cd "$1" && pwd)/bin:$PATH"
else
	windows=0
	root=$(cd "$(dirname "$0")/../.." && pwd)
	prefix=$(cd "$1" && pwd)
fi

# consumer <name> <cmake arguments...>: configure, build and run one consumer.
consumer() {
	local dir="consumer-$1"
	shift
	echo "::group::consumer ($dir)"
	cmake -S "$root/ci/consumer" -B "$dir" -DCMAKE_BUILD_TYPE=Release "$@"
	cmake --build "$dir" --config Release
	if [ -x "$dir/consumer" ]; then "$dir/consumer"; else "$dir/Release/consumer.exe"; fi
	echo "::endgroup::"
}

consumer shared -DCMAKE_PREFIX_PATH="$prefix"
if [ $windows = 1 ]; then
	consumer static -DMAFIANET_CONSUMER_STATIC=ON -DCMAKE_PREFIX_PATH="$prefix;$vcpkg"
	exit 0
fi
consumer static -DMAFIANET_CONSUMER_STATIC=ON -DCMAKE_PREFIX_PATH="$prefix"
consumer static-unofficial -DMAFIANET_CONSUMER_STATIC=ON -DCMAKE_DISABLE_FIND_PACKAGE_sodium=ON \
	-DCMAKE_PREFIX_PATH="$prefix;$root/ci/sodium-provider/unofficial-sodium"
if [ "$(uname -s)" = "Linux" ]; then
	consumer static-nopc -DMAFIANET_CONSUMER_STATIC=ON -DCMAKE_DISABLE_FIND_PACKAGE_PkgConfig=ON -DCMAKE_PREFIX_PATH="$prefix"
fi
