#!/bin/bash
set -euo pipefail
here=$(cd "$(dirname "$0")" && pwd)
dest=${1:?usage: build-trace-loader.sh NEW_DIRECTORY reader|control|resource|state|clock HEX_NONCE}
case ${2:-} in reader) mode=0;; control) mode=1;; resource) mode=2;; state) mode=3;; clock) mode=4;; *) exit 2;; esac
nonce=${3:?use the same nonzero 16-digit hexadecimal nonce for the reader}
[[ "$nonce" =~ ^[a-fA-F0-9]{16}$ && "$nonce" != 0000000000000000 ]] || exit 2
# Reuse the isolated RX2 build, the seed hash check and the boot image verifier.
TRACE_MODE=$mode TRACE_NONCE=$nonce bash "$here/build-npa-loader.sh" "$dest" trace
