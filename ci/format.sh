#!/usr/bin/env bash
# Formats MafiaNet's C++ sources with clang-format (see .clang-format and
# .clang-format-ignore).
#
#   ci/format.sh          reformat in place
#   ci/format.sh --check  list the files that are not formatted; exit 1 if any
#
# CI pins clang-format 18.1.8 (pip install clang-format==18.1.8); other
# versions can format a few constructs differently. Set CLANG_FORMAT to use a
# specific binary.
set -euo pipefail
cd "$(dirname "$0")/.."

clang_format=${CLANG_FORMAT:-clang-format}
export clang_format

files() {
	git ls-files -z -- \
		'Source/*.cpp' 'Source/*.h' \
		'Tests/*.cpp' 'Tests/*.h' \
		'Samples/*.cpp' 'Samples/*.h' \
		'DependentExtensions/*.cpp' 'DependentExtensions/*.h' \
		'Benchmarks/*.cpp' 'Benchmarks/*.h'
}

jobs=$(getconf _NPROCESSORS_ONLN)

if [ "${1:-}" = "--check" ]; then
	# Compares clang-format's output with each file rather than using
	# --dry-run --Werror: with SeparateDefinitionBlocks, clang-format 18
	# reports no-op replacements on files that are already formatted. A file
	# listed in .clang-format-ignore produces no output and is skipped.
	unformatted=$(files | xargs -0 -n 20 -P "$jobs" sh -c '
		for f in "$@"; do
			out=$("$clang_format" "$f"; printf x)
			if [ "$out" != "x" ] && [ "$out" != "$(cat "$f"; printf x)" ]; then
				echo "$f"
			fi
		done' sh)
	if [ -n "$unformatted" ]; then
		echo "Not formatted (run ci/format.sh):"
		echo "$unformatted"
		exit 1
	fi
	exit 0
fi

run() {
	files | xargs -0 -n 50 -P "$jobs" "$clang_format" -i
}

run
# A first pass over code that was never formatted can leave a trailing comment
# that a second pass aligns differently; formatting in place, run again so one
# invocation always ends stable.
run
