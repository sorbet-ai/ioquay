# shellcheck shell=bash
# Sourced by the ci/ scripts (each one is a job of .github/workflows/ci.yml, run the same way on
# GitHub and here by ci/local.sh). ci/common.sh, the start every repository's shares: moves to the
# checkout's root; os, jobs, need.
# shellcheck source=ci/common.sh
. "$(dirname "${BASH_SOURCE[0]}")/common.sh"
