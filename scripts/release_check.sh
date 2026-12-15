#!/bin/sh
# Pre-release consistency checks for the minimax-code-cpp source tree: the `mcode` CLI and the
# C++ SDK in src/code-sdk. Read-only: it never builds, tags or publishes. The reference
# packages/code-sdk/scripts/release-check.mjs is npm-specific (registry configuration, npm
# publish, tarball contents, install smoke test); the checks below are its C++ counterparts.
#
#   sh scripts/release_check.sh [--root DIR]
#
# Exit status: 0 when every check passes, 1 when any check fails, 2 on a usage error.

set -u

usage() {
  echo "usage: sh scripts/release_check.sh [--root DIR]" >&2
}

script_dir=$(cd "$(dirname "$0")" && pwd)
root="$script_dir/.."
while [ $# -gt 0 ]; do
  case "$1" in
    --root)
      if [ $# -lt 2 ]; then
        usage
        exit 2
      fi
      root=$2
      shift 2
      ;;
    -h | --help)
      usage
      exit 0
      ;;
    *)
      echo "unknown option: $1" >&2
      usage
      exit 2
      ;;
  esac
done
root=$(cd "$root" && pwd) || exit 2

failures=0
fail() {
  echo "FAIL: $*" >&2
  failures=$((failures + 1))
}
pass() {
  echo "OK: $*"
}

# True when semantic version $1 (X.Y.Z) is at least $2.
at_least() {
  [ "$(printf '%s\n%s\n' "$2" "$1" | sort -t . -k1,1n -k2,2n -k3,3n | tail -n 1)" = "$1" ]
}

# ---- 1. Release files ----------------------------------------------------------------------------
release_files="README.md LICENSE NOTICE CMakeLists.txt src/main.cc src/version.h
src/code-sdk/client.h src/code-sdk/thread.h src/code-sdk/types.h src/code-sdk/errors.h
src/code-sdk/client.cc"
missing=0
for file in $release_files; do
  if [ ! -f "$root/$file" ]; then
    fail "release file is missing: $file"
    missing=1
  fi
done
[ "$missing" -eq 0 ] && pass "release files are present"

# ---- 2. CLI version ------------------------------------------------------------------------------
cli_version=""
if [ -f "$root/src/version.h" ]; then
  cli_version=$(sed -n 's/^inline constexpr const char\* kVersion = "\([^"]*\)";.*/\1/p' \
    "$root/src/version.h" | head -n 1)
fi
if printf '%s\n' "$cli_version" | grep -Eq '^[0-9]+\.[0-9]+\.[0-9]+$'; then
  pass "CLI version $cli_version in src/version.h (kVersion)"
else
  fail "src/version.h kVersion must be X.Y.Z, found '${cli_version:-nothing}'"
  cli_version=""
fi

# ---- 3. SDK minimum CLI version ------------------------------------------------------------------
# The SDK's floor (client.cc kMinCliVersion) mirrors the reference MIN_CLI_VERSION; a CLI release
# must satisfy it, or the SDK would reject the release it ships with.
sdk_floor=""
if [ -f "$root/src/code-sdk/client.cc" ]; then
  sdk_floor=$(sed -n 's/.*kMinCliVersion\[3\] = {\([0-9]*\), *\([0-9]*\), *\([0-9]*\)}.*/\1.\2.\3/p' \
    "$root/src/code-sdk/client.cc" | head -n 1)
fi
if printf '%s\n' "$sdk_floor" | grep -Eq '^[0-9]+\.[0-9]+\.[0-9]+$'; then
  pass "C++ SDK minimum CLI version is $sdk_floor (client.cc kMinCliVersion)"
  if [ -n "$cli_version" ]; then
    if at_least "$cli_version" "$sdk_floor"; then
      pass "CLI $cli_version satisfies the SDK minimum $sdk_floor"
    else
      fail "CLI $cli_version is older than the SDK minimum $sdk_floor"
    fi
  fi
else
  fail "src/code-sdk/client.cc must define kMinCliVersion as {X, Y, Z}"
fi

# The Python SDK in this repository keeps its own copy of the same floor.
py_floor=""
py_cli="$root/code-sdk-python/src/minimax_code/_cli.py"
if [ -f "$py_cli" ]; then
  py_floor=$(sed -n 's/^MIN_CLI_VERSION = (\([0-9]*\), *\([0-9]*\), *\([0-9]*\)).*/\1.\2.\3/p' \
    "$py_cli" | head -n 1)
fi
if [ -n "$py_floor" ] && [ "$py_floor" = "$sdk_floor" ]; then
  pass "Python SDK minimum CLI version matches the C++ SDK ($py_floor)"
else
  fail "Python SDK MIN_CLI_VERSION '${py_floor:-missing}' must match the C++ SDK '${sdk_floor:-missing}'"
fi

# ---- 4. Build inputs -----------------------------------------------------------------------------
# Every .cc under src/ must be compiled by CMakeLists.txt, and every source it names must exist.
unlisted=0
for source in $(cd "$root" && find src -name '*.cc' | sort); do
  if ! grep -qF "$source" "$root/CMakeLists.txt"; then
    fail "source is not listed in CMakeLists.txt: $source"
    unlisted=1
  fi
done
[ "$unlisted" -eq 0 ] && pass "every src/**/*.cc is listed in CMakeLists.txt"

absent=0
for source in $(grep -oE 'src/[A-Za-z0-9_/.-]+\.(cc|h)' "$root/CMakeLists.txt" | sort -u); do
  if [ ! -f "$root/$source" ]; then
    fail "CMakeLists.txt names a file that does not exist: $source"
    absent=1
  fi
done
[ "$absent" -eq 0 ] && pass "every source named in CMakeLists.txt exists"

# ---- 5. Public text ------------------------------------------------------------------------------
# The shipped surface is README, LICENSE, NOTICE, CMakeLists.txt and src/. Tests are not shipped.
surface="README.md LICENSE NOTICE CMakeLists.txt src"
local_path='/home/[^/[:space:]]+/|/Users/|/root/|/private/var/folders/|[A-Za-z]:\\Users\\'
credential='sk-[A-Za-z0-9_-]{20,}|AKIA[0-9A-Z]{16}'
leaks=0
for pattern_name in "local user path" "embedded credential"; do
  if [ "$pattern_name" = "local user path" ]; then pattern=$local_path; else pattern=$credential; fi
  hits=$(cd "$root" && grep -rEln -- "$pattern" $surface 2>/dev/null)
  if [ -n "$hits" ]; then
    for hit in $hits; do
      fail "$pattern_name in shipped file: $hit"
    done
    leaks=1
  fi
done
[ "$leaks" -eq 0 ] && pass "shipped files contain no local user paths or embedded credentials"

if [ "$failures" -ne 0 ]; then
  echo "release check failed: $failures problem(s)" >&2
  exit 1
fi
echo "release check passed"
exit 0
