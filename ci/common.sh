# shellcheck shell=bash
# The start of every repository's ci/lib.sh (sourced by it): one of the two ci/ files the
# repositories share, with ci/local_lib.sh (the local runs'). Their one source is ioquay's ci/
# (sorbet-ai/ioquay): change them there only. Every other repository holds them as they are at the
# ioquay commit in its ci/common.pin, and its lint checks that (common_check): a copy that differs
# fails before a push.
# bash 3.2 too: macOS runs the ci/ scripts with /bin/bash.
#
# Moves to the checkout's root and gives:
#   os               windows | macos | linux: this machine's
#   jobs             the parallel jobs for builds and tests: $JOBS, else the CPU count
#   need <tool...>   stops (exit 127) with one message naming every tool not on the PATH. In a local
#                    run (not on GitHub) also every tool the job's GitHub runner would not have: one
#                    neither on the runner images (runner_tools_<os> below) nor installed by the
#                    workflow's setup (ci/lib.sh's setup_tools_<os>, when it has one). The job's
#                    runner OS is $CI_RUNNER_OS (ci/local_lib.sh's ci_job), else this machine's: a
#                    script that works here but would fail on the runner fails here first.
#   common_check     (the lint) ci/common.sh and ci/local_lib.sh are ioquay's at ci/common.pin
set -euo pipefail
cd "$(dirname "${BASH_SOURCE[0]}")/.."
case "$(uname -s)" in MINGW* | MSYS* | CYGWIN*) os=windows ;; Darwin) os=macos ;; *) os=linux ;; esac
# shellcheck disable=SC2034 # for the sourcing scripts
jobs="${JOBS:-$( (nproc || sysctl -n hw.ncpu) 2> /dev/null || echo 4)}"

# The tools the ci/ scripts may take from GitHub's runner images, per OS: only those on every image
# of that OS a workflow pins (ubuntu-22.04, -24.04, -26.04; macos-15, -26, arm64; windows-2022), as
# their readmes list them (github.com/actions/runner-images, images/*/*-Readme.md; checked
# 2026-12-20). Not on Windows: unzip, zip, python3, make, cc (Git
# Bash's tools are the ones listed). Not on macOS: python (python3 is), docker, sha256sum.
# shellcheck disable=SC2034 # read by need, by name
runner_tools_linux="apt-get awk c++ cargo cc clang clang++ cmake ctest curl docker file gh git grep jq make
  ninja pkg-config python python3 rustup sed sha256sum sudo tar unzip xvfb-run zip"
# shellcheck disable=SC2034 # read by need, by name
runner_tools_macos="awk c++ cargo cc clang clang++ cmake codesign ctest curl ditto file gh git grep hdiutil
  iconutil jq lipo make ninja otool python3 rustup sed shasum sips tar unzip xcrun zip"
# shellcheck disable=SC2034 # read by need, by name
runner_tools_windows="awk cargo clang clang++ cmake cmd ctest curl cygpath docker gh git grep jq msiexec ninja
  pwsh python rustup sed sha256sum tar"

need() {
  local t missing="" absent="" runner="${CI_RUNNER_OS:-$os}" listed=""
  for t in "$@"; do command -v "$t" > /dev/null 2>&1 || missing="$missing $t"; done
  if [ -z "${GITHUB_ACTIONS:-}" ]; then
    case "$runner" in linux | macos | windows) ;; *) echo "ci: CI_RUNNER_OS=$runner: linux, macos or windows" >&2; exit 2 ;; esac
    eval "listed=\"\$runner_tools_$runner \${setup_tools_$runner:-}\""
    listed=" $(printf '%s' "$listed" | tr '\n' ' ') "
    for t in "$@"; do case "$listed" in *" ${t##*/} "*) ;; *) absent="$absent ${t##*/}" ;; esac; done
  fi
  [ -z "$missing$absent" ] && return 0
  if [ -n "$missing" ]; then
    echo "ci: missing tool(s) on the PATH:$missing (a runner image update may have dropped them: install them in the workflow's setup)" >&2
    if [ -n "${GITHUB_ACTIONS:-}" ]; then echo "::error::missing tool(s):$missing"; fi
  fi
  if [ -n "$absent" ]; then
    echo "ci: not on GitHub's $runner runners:$absent (not on their images, ci/common.sh's runner_tools_$runner, nor installed by the workflow, ci/lib.sh's setup_tools_$runner): do without it, or install it in the workflow's setup and list it in setup_tools_$runner" >&2
  fi
  exit 127
}

common_check() {
  local pin d f bad=""
  need git
  pin="$(cat ci/common.pin 2> /dev/null || true)"
  case "$pin" in
  *[!0-9a-f]* | "") pin="" ;;
  *) [ ${#pin} = 40 ] || pin="" ;;
  esac
  [ -n "$pin" ] || { echo "ci: ci/common.pin: an ioquay commit (40 hex digits) is needed" >&2; exit 1; }
  d="$(mktemp -d)"
  git init --quiet "$d"
  git -C "$d" fetch --quiet --depth 1 https://github.com/sorbet-ai/ioquay.git "$pin" ||
    { rm -rf "$d"; echo "ci: ioquay has no commit $pin (ci/common.pin): pin one of its main's" >&2; exit 1; }
  # (the blobs: git hash-object makes the file's as git would commit it, whatever its line endings here)
  for f in ci/common.sh ci/local_lib.sh; do
    [ "$(git -C "$d" rev-parse "FETCH_HEAD:$f")" = "$(git hash-object -- "$f")" ] || bad="$bad $f"
  done
  rm -rf "$d"
  if [ -z "$bad" ]; then
    echo "ci/common.sh and ci/local_lib.sh: ioquay's at ${pin:0:12}"
    return 0
  fi
  echo "ci: not ioquay's at ${pin:0:12} (ci/common.pin):$bad. These files are changed in ioquay only; here they are copied from an ioquay commit, which ci/common.pin names: git -C <ioquay> show <commit>:<file> > <file>" >&2
  if [ -n "${GITHUB_ACTIONS:-}" ]; then echo "::error::not ioquay's at ${pin:0:12} (ci/common.pin):$bad"; fi
  exit 1
}
