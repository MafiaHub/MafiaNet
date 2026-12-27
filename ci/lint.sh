#!/usr/bin/env bash
# Repository rules CI enforces (AGENTS.md), runnable locally from the repository root:
#   ci/lint.sh
# Formatting is checked separately (ci/format.sh --check), and the workflows by actionlint and
# zizmor (the lint job in .github/workflows/build.yml).
set -uo pipefail

status=0
fail() {
	echo "::error::$1"
	echo "$2"
	status=1
}

# File names under Source/ are snake_case.
bad=$(find Source/include Source/src -type f \( -name '*.h' -o -name '*.cpp' \) | grep -E '/[^/]*[A-Z][^/]*$')
[ -z "$bad" ] || fail "Non-snake_case file names under Source/" "$bad"

# Library headers include each other only as "mafianet/<name>.h": a bare #include "string.h"
# inside include/mafianet/ would resolve to the library's own string.h instead of the C header.
bad=$(grep -rnE '^\s*#include "[a-z0-9_]+\.h"' Source/include/mafianet | while IFS=: read -r file line rest; do
	name=$(echo "$rest" | sed -E 's/.*"([^"]+)".*/\1/')
	[ -e "Source/include/mafianet/$name" ] && echo "$file:$line: $rest"
done)
[ -z "$bad" ] || fail 'Bare includes of library headers (use "mafianet/<name>.h")' "$bad"

# windows.h defines min and max as macros unless NOMINMAX is set, which a game may not do:
# public headers write (std::min)(a, b) and (std::numeric_limits<T>::max)().
bad=$(git grep -nE '::(min|max)[[:space:]]*\(' -- Source/include/mafianet)
[ -z "$bad" ] || fail "Unprotected min/max in a public header (write (std::min)(a, b))" "$bad"

# IPv6 is always compiled in; defines.h turns a leftover RAKNET_SUPPORT_IPV6=0 into an #error.
bad=$(git grep -n RAKNET_SUPPORT_IPV6 -- Source Tests Samples DependentExtensions ':!Source/include/mafianet/defines.h')
[ -z "$bad" ] || fail "RAKNET_SUPPORT_IPV6 was removed (IPv6 is always compiled in)" "$bad"

# The DataStructures containers, the rakMalloc/OP_NEW allocator layer, alloca and the
# _FILE_AND_LINE_ parameters were replaced by std:: containers, new/delete and smart pointers
# (docs/advanced/migrating-to-std-containers.rst).
bad=$(git grep -nE 'DataStructures::|ds_[a-z_]+\.h|rakMalloc|rakFree|OP_NEW|OP_DELETE|memory_override\.h|\balloca\(|RakNetSmartPtr|_FILE_AND_LINE_|MAX_UNSIGNED_LONG' -- Source Tests Samples DependentExtensions Benchmarks)
[ -z "$bad" ] || fail "Removed containers/allocators are back (use std:: containers, new/delete, smart pointers)" "$bad"

# No anonymous namespaces, except one justified on its own line:
# `namespace // anonymous namespace required: <why>`.
bad=$(git grep -nE '^[[:space:]]*namespace[[:space:]]*(\{.*|//.*)?[[:space:]]*$' -- Source Tests Samples Benchmarks DependentExtensions | grep -v 'anonymous namespace required:')
[ -z "$bad" ] || fail "Anonymous namespaces are forbidden (see AGENTS.md)" "$bad"

exit $status
