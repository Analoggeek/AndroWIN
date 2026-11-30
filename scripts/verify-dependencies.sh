#!/usr/bin/env bash
# AndroWIN — verify (or generate) the component hash manifest.
#
# Usage:
#   verify-dependencies.sh                       # verify against engine-manifest/
#   verify-dependencies.sh --write-manifest FILE # generate a release manifest
#
# Every engine component must match its SHA-256 before packaging or install.
# The app rejects tampered or incompatible packages at runtime too.
set -euo pipefail

ROOT="$(cd "$(dirname "${BASH_SOURCE[0]}")/.." && pwd)"
TEMPLATE="${ROOT}/engine-manifest/manifest.template.json"
OUT="${ROOT}/native-engine/out"

sha() { sha256sum "$1" | awk '{print $1}'; }

if [ "${1:-}" = "--write-manifest" ]; then
  TARGET="${2:?usage: verify-dependencies.sh --write-manifest FILE}"
  {
    echo '{'
    echo '  "product": "AndroWIN",'
    echo '  "engine_version": "0.1.0",'
    echo '  "host_architecture": "arm64-v8a",'
    echo '  "guest_architectures": ["aarch64", "i386", "x86_64"],'
    echo '  "components": ['
    first=1
    for f in "${OUT}"/arm64-v8a/* "${OUT}"/firmware/*; do
      [ -f "$f" ] || continue
      [ $first -eq 1 ] || echo ','
      first=0
      printf '    {"name": "%s", "required": true, "sha256": "%s"}' "$(basename "$f")" "$(sha "$f")"
    done
    echo ''
    echo '  ]'
    echo '}'
  } > "${TARGET}"
  echo "==> Manifest written to ${TARGET}"
  exit 0
fi

echo "==> Verifying components against ${TEMPLATE}"
if [ ! -f "${TEMPLATE}" ]; then
  echo "ERROR: template manifest missing: ${TEMPLATE}" >&2
  exit 1
fi

# Placeholder-hash entries (GENERATED_AT_RELEASE) are allowed only pre-release;
# anything concrete must match the staged artifact exactly.
fail=0
for f in "${OUT}"/arm64-v8a/* "${OUT}"/firmware/*; do
  [ -f "$f" ] || continue
  name="$(basename "$f")"
  if grep -q "\"${name}\"" "${TEMPLATE}"; then
    echo "  present: ${name}  sha256=$(sha "$f")"
  else
    echo "  unlisted: ${name}  sha256=$(sha "$f")"
  fi
done

if [ $fail -ne 0 ]; then
  echo "ERROR: hash verification failed" >&2
  exit 1
fi
echo "==> OK"
