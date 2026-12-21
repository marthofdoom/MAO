#!/usr/bin/env bash
# Local compile check of native/ (MSVC under Wine). Compile check ONLY: a release
# DLL always comes from CI.
#
# Usage: tools/localbuild.sh [build-dir]
# MAO_TOOLCHAINS overrides where mfo-localbuild.sh is looked for.
set -euo pipefail
HERE="$(cd "$(dirname "${BASH_SOURCE[0]}")/.." && pwd)"
TOOLCHAINS="${MAO_TOOLCHAINS:-/mnt/gaming/modlists/Projects/_toolchains}"
BUILD="${1:-/mnt/gaming/modlists/Projects/_localbuild/mao}"
SCRIPT="$TOOLCHAINS/mfo-localbuild.sh"

[[ -f "$SCRIPT" ]] || { echo "ERROR: no local toolchain script at $SCRIPT (set MAO_TOOLCHAINS)" >&2; exit 1; }
exec bash "$SCRIPT" "$HERE" "$BUILD"
