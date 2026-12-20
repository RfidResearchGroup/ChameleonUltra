#!/bin/bash
# Format the C sources with clang-format and the repository's .clang-format.
# With --check, report the files that need formatting and change nothing.
#
# Output differs between clang-format versions, so CI and contributors use the same one: uv runs the
# pinned version. To use a clang-format you installed yourself, set CLANG_FORMAT to its path. It must be
# the same version.
set -euo pipefail

CLANG_FORMAT_VERSION=22.1.8

case "${1:-}" in
    "") args=(-i) ;;
    --check) args=(--dry-run --Werror --ferror-limit=1) ;;
    *) echo "Usage: $0 [--check]" >&2; exit 2 ;;
esac

cd "$(git rev-parse --show-toplevel)"

if [[ -n "${CLANG_FORMAT:-}" ]]; then
    clang_format=("$CLANG_FORMAT")
    if ! "$CLANG_FORMAT" --version | grep -q " ${CLANG_FORMAT_VERSION}\$"; then
        echo "$CLANG_FORMAT is not clang-format ${CLANG_FORMAT_VERSION}. Its output may differ from CI's." >&2
        exit 1
    fi
else
    clang_format=(uvx --quiet --from "clang-format==${CLANG_FORMAT_VERSION}" clang-format)
fi

# Tracked files only, so build output is left alone. clang-format skips the files in .clang-format-ignore.
if ! git ls-files -z -- '*.c' '*.h' | xargs -0 "${clang_format[@]}" --style=file "${args[@]}"; then
    if [[ "${1:-}" == "--check" ]]; then
        echo "Some C files need formatting. Run resource/tools/format_c.sh and commit the result." >&2
    fi
    exit 1
fi
