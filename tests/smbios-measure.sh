#!/usr/bin/env bash
# SPDX-License-Identifier: MIT
set -euo pipefail
directory=$(mktemp -d "${WORK:?}/smbios-tests.XXXXXX")
trap 'rm -rf -- "$directory"' EXIT
ulimit -c 0
tar -xf "$WORK/upstream.tar" -C "$directory" \
    src/Kconfig src/tcgbios.c src/std/tcg.h src/std/smbios.h src/types.h
for patch in patches/0001-tpm-platform-authorization.patch \
    patches/0003-normalized-smbios-measurement.patch; do
    patch --batch --forward --fuzz=0 -p1 -d "$directory" -i "$PWD/$patch"
done

# SeaBIOS function definitions end with an unindented closing brace.
awk '
  /^(smbios_normalized_copy|tpm_smbios_measure)\(/ {
      name = $0; sub(/\(.*/, "", name)
      if (seen[name]++ || previous !~ /^(static )?(u32|void)$/) { bad = 1; exit }
      print previous; active = 1; count++
  }
  active { print }
  active && /^}/ { active = 0 }
  { previous = $0 }
  END {
      if (count != 2 || active || bad) {
          print "Missing or ambiguous SMBIOS measurement functions" > "/dev/stderr"
          exit 1
      }
  }
' "$directory/src/tcgbios.c" > "$directory/smbios-functions.h"

for normalized in 0 1; do
    "${CC:-gcc}" -std=gnu11 -O1 -g -Wall -Wextra -Werror \
        -fsanitize=address,undefined -fno-sanitize-recover=all \
        -DCONFIG_TCGBIOS_NORMALIZED_SMBIOS="$normalized" \
        -I"$directory/src" -I"$directory" tests/smbios-measure.c \
        -o "$directory/smbios-measure"
    "$directory/smbios-measure"
done
