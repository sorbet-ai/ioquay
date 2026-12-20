#!/usr/bin/env bash
# Runs the jobs of .github/workflows/ci.yml on the commit checked out here, before a push: the same
# ci/build.sh GitHub runs, each job in its own clean clone of the commit, all three at once
# (ci/local_lib.sh: the run's folders, the slots, the Mac; any number of runs at once).
#   build-windows  on this machine, when it is Windows (Git Bash; Visual Studio as on the runner)
#   build-macos    on this machine when it is a Mac, else on the Mac named by `git config ci.mac`
#   build-linux    in Docker on this machine: ci/linux.Dockerfile, the ubuntu runner's twin,
#                  4 CPUs (--cpuset-cpus=0-3)
# The self-test opens no real audio device (null and fake backends) and opens no MIDI input of this
# machine (it lists them), as on GitHub. A slot keeps build/ (later builds are incremental).
# Submodules come from their URLs, as on GitHub, so a submodule commit that is not pushed fails
# here too.
#
# Usage: ci/local.sh [--fresh] [<job>...]     jobs: build-windows build-macos build-linux (default: all)
# Exit status: 0 when every job passed.
set -euo pipefail
. "$(dirname "$0")/local_lib.sh"
all="build-windows build-macos build-linux"
keep="/build"
ci_init "$all" "$all" "$@"

# shellcheck disable=SC2329 # run by ci_job
linux_job() { # in Docker: ci/linux.Dockerfile's image, tagged by its inputs' hash
  local image user=--user=0 # Windows: Docker Desktop's mounts take any user's files
  command -v docker > /dev/null || { echo "ci: no docker on the PATH" >&2; return 127; }
  image="ci-$name-linux:$(cat ci/linux.Dockerfile ci/common.sh ci/lib.sh ci/linux-setup.sh | git hash-object --stdin | cut -c1-12)"
  docker image inspect "$image" > /dev/null 2>&1 || docker build -t "$image" -f ci/linux.Dockerfile ci
  [ "$os" = windows ] || user="--user=$(id -u):$(id -g)"
  MSYS_NO_PATHCONV=1 docker run --rm --cpuset-cpus=0-3 "$user" -e JOBS -v "$(pwd -W 2> /dev/null || pwd):/src" -w /src "$image" ci/build.sh
}

ci_job build-windows windows ci/build.sh &
ci_job build-macos mac ci/build.sh &
ci_job build-linux linux linux_job &
wait
ci_summary
