#!/bin/sh
set -eu
cd "$(dirname "$0")"
cli="${ARDUINO_CLI:-arduino-cli}"
build_dir="${ELDER_BUILD_DIR:-${TMPDIR:-/tmp}/elder-box-F413ZH}"
fqbn=STMicroelectronics:stm32:Nucleo_144:pnum=NUCLEO_F413ZH
"$cli" version
"$cli" core list
if ! "$cli" core list | grep -Eq '^STMicroelectronics:stm32[[:space:]]+2\.11\.0([[:space:]]|$)'; then
  printf '%s\n' 'Install STMicroelectronics:stm32@2.11.0 first (see README.md).' >&2
  exit 1
fi
mkdir -p "$build_dir"
build_dir="$(cd "$build_dir" && pwd)"
"$cli" compile --fqbn "$fqbn" --build-property 'compiler.cpp.extra_flags=-DSERIAL_RX_BUFFER_SIZE=4096' \
  --build-path "$build_dir" .
printf 'Firmware build directory: %s\n' "$build_dir"
