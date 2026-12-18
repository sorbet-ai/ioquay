# shellcheck shell=bash
# Sourced by the ci/ scripts (each one is a job of .github/workflows/ci.yml, run the same way on
# GitHub and here by ci/local.sh). Moves to the checkout's root and gives:
#   need <tool...>   stops (exit 127) with one clear message naming every tool not on the PATH
#   jobs             the parallel jobs for builds and tests: $JOBS, else the CPU count
# (bash 3.2 too: macOS runs these with /bin/bash)
set -euo pipefail
cd "$(dirname "${BASH_SOURCE[0]}")/.."
need() {
  local t missing=""
  for t in "$@"; do command -v "$t" > /dev/null 2>&1 || missing="$missing $t"; done
  [ -z "$missing" ] && return 0
  echo "ci: missing tool(s) on the PATH:$missing (a runner image update may have dropped them: install them in the workflow's setup)" >&2
  if [ -n "${GITHUB_ACTIONS:-}" ]; then echo "::error::missing tool(s):$missing"; fi
  exit 127
}
# shellcheck disable=SC2034 # for the sourcing scripts
jobs="${JOBS:-$( (nproc || sysctl -n hw.ncpu) 2> /dev/null || echo 4)}"
