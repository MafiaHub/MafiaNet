#!/usr/bin/env bash
# Runs every libFuzzer harness of a build for a while, each from Tests/Fuzz/corpus/<name> merged into
# <corpus-root>/<name> (kept there, so a cached corpus keeps growing). A crash's input is written to
# fuzz-artifacts/<name>-*: minimize it and add it to Tests/Fuzz/corpus/<name>/ with the fix.
#   ci/fuzz.sh <build-dir> <seconds-per-harness> <corpus-root>
set -uo pipefail

build=$1
seconds=$2
corpus=$3
export ASAN_OPTIONS=${ASAN_OPTIONS:-detect_leaks=0}
export UBSAN_OPTIONS=${UBSAN_OPTIONS:-print_stacktrace=1:halt_on_error=1}

mkdir -p fuzz-artifacts
status=0
found=0
for harness in "$build"/Tests/Fuzz/*_fuzz; do
	[ -x "$harness" ] || continue
	found=1
	name=$(basename "$harness" _fuzz)
	mkdir -p "$corpus/$name"
	cp -n Tests/Fuzz/corpus/"$name"/* "$corpus/$name"/ 2>/dev/null || true
	echo "::group::$name"
	"$harness" "$corpus/$name" -max_total_time="$seconds" -print_final_stats=1 \
		-artifact_prefix=fuzz-artifacts/"$name"- || status=1
	echo "::endgroup::"
done
if [ $found = 0 ]; then
	echo "::error::No fuzz harness in $build/Tests/Fuzz"
	exit 1
fi
exit $status
