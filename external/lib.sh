# shellcheck shell=bash
# What the external/ scripts share; sourced by them, not run. EXT can be set before: where the downloaded files
# go (default: this directory, external/). The scripts that fill it are run by hand; mkimage26.py reads the
# result (FACEID_V165: external/faceid/Vision.framework).
EXT_DIR=$(cd "$(dirname "${BASH_SOURCE[0]}")" && pwd)
EXT=${EXT:-$EXT_DIR}

ext_need() {
	local tool
	for tool in "$@"; do
		command -v "$tool" > /dev/null 2>&1 || ext_die "$tool is needed (put it on PATH)"
	done
}

ext_die() {
	echo "external: $*" >&2
	exit 1
}
