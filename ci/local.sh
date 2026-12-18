#!/usr/bin/env bash
# Runs the jobs of .github/workflows/ci.yml on the commit checked out here, before a push: the same
# ci/build.sh GitHub runs, each job in its own clean clone of the commit, all three at once.
#   build-windows  on this machine, when it is Windows (Git Bash; Visual Studio as on the runner)
#   build-macos    on this machine when it is a Mac, else on the Mac named by `git config ci.mac`
#                  (an ssh host): the commit goes there with git push (to a bare repository in
#                  ~/ci-work), never as a copy of files
#   build-linux    in Docker on this machine: ci/linux.Dockerfile, the ubuntu runner's twin,
#                  4 CPUs (--cpuset-cpus=0-3)
# Builds and tests run 4 at once (JOBS=4). The self-test opens no real audio device (null and fake
# backends) and opens no MIDI input of this machine (it lists them), as on GitHub.
# The clones are in `git config ci.work` (default ~/.cache/ci-work): <repo>-windows, <repo>-linux,
# and on the Mac ~/ci-work/<repo>; kept between runs with their build/ (later builds are
# incremental; --fresh removes it). Their submodules come from their URLs, as on GitHub, so a
# submodule commit that is not pushed fails here too. Logs: <ci.work>/logs/<repo>-<commit>/.
# Uncommitted changes are not in the run (it says so).
#
# Usage: ci/local.sh [--fresh] [<job>...]     jobs: build-windows build-macos build-linux (default: all)
# Exit status: 0 when every job passed.
set -euo pipefail
root="$(cd "$(dirname "$0")/.." && pwd)"
cd "$root"
name="$(basename "$root")"
commit="$(git rev-parse HEAD)"
fresh=0
if [ "${1:-}" = --fresh ]; then fresh=1; shift; fi
all="build-windows build-macos build-linux"
want="${*:-$all}"
for j in $want; do
  case " $all " in *" $j "*) ;; *) echo "ci/local.sh: no job $j (jobs: $all)" >&2; exit 2 ;; esac
done
wants() { case " $want " in *" $1 "*) return 0 ;; *) return 1 ;; esac; }

work="$(git config --get ci.work || echo "$HOME/.cache/ci-work")"
logs="$work/logs/$name-${commit:0:12}"
mkdir -p "$logs"
rm -f "$logs"/*.status
if [ -n "$(git status --porcelain)" ]; then
  echo "ci/local.sh: uncommitted changes are not in this run (it tests ${commit:0:12})" >&2
fi
case "$(uname -s)" in MINGW* | MSYS* | CYGWIN*) os=windows ;; Darwin) os=macos ;; *) os=linux ;; esac
ssh_cmd="$(command -v ssh || true)" # Git Bash: Windows' OpenSSH (its agent holds the keys)
keep="-e /build"
[ "$fresh" = 0 ] || keep=""

# the commit in a clean clone <dir> of this checkout, its submodules from their URLs; build/ stays
# unless --fresh
# shellcheck disable=SC2329 # run by the jobs
sync_clone() { # <dir>
  local c="$1"
  [ -d "$c/.git" ] || git clone --quiet --no-checkout "$root" "$c"
  git -C "$c" fetch --quiet --force "$root" "$commit"
  git -C "$c" checkout --quiet --force --detach "$commit"
  git -C "$c" submodule --quiet sync --recursive
  git -C "$c" submodule --quiet update --init --recursive --force
  # shellcheck disable=SC2086 # $keep: words
  git -C "$c" clean -ffdxq $keep
  git -C "$c" submodule --quiet foreach --recursive git clean -ffdxq
}

# job <name> <command...>: runs it, its output in <logs>/<name>.log, its result and time in
# <logs>/<name>.status
job() {
  local j="$1" t0 rc=0
  shift
  wants "$j" || return 0
  t0=$(date +%s)
  echo "  $j: started ($logs/$j.log)"
  # started apart and then waited for: in a `cmd || rc=$?` list, set -e would be off inside cmd
  ("$@") > "$logs/$j.log" 2>&1 &
  wait $! || rc=$?
  echo "$rc $(($(date +%s) - t0))" > "$logs/$j.status"
  if [ "$rc" = 0 ]; then echo "  $j: passed"; else echo "  $j: FAILED (exit $rc)"; fi
}

# shellcheck disable=SC2329 # run by job
here_job() { # <clone>: the build job here, on this machine's own OS
  sync_clone "$1"
  cd "$1"
  JOBS=4 ci/build.sh
}

# shellcheck disable=SC2329 # run by job
mac_job() { # here on a Mac, else on ci.mac over ssh
  if [ "$os" = macos ]; then
    here_job "$work/$name-macos"
    return
  fi
  local mac
  mac="$(git config --get ci.mac)" || { echo "no Mac: set one with git config ci.mac <ssh host>" >&2; return 2; }
  [ -n "$ssh_cmd" ] || { echo "ci: no ssh on the PATH" >&2; return 127; }
  "$ssh_cmd" -o BatchMode=yes "$mac" "mkdir -p ci-work && { [ -d ci-work/$name.git ] || git init --quiet --bare ci-work/$name.git; }"
  GIT_SSH_COMMAND="$ssh_cmd" git push --quiet --force "$mac:ci-work/$name.git" "$commit:refs/heads/ci"
  # shellcheck disable=SC2087 # expanded here on purpose (the names), the rest quoted for the Mac
  "$ssh_cmd" -o BatchMode=yes "$mac" bash -s << MAC
set -euo pipefail
export PATH="/opt/homebrew/bin:/usr/local/bin:\$PATH" JOBS=4
cd ci-work
[ -d "$name/.git" ] || git clone --quiet --no-checkout "$name.git" "$name"
cd "$name"
git fetch --quiet --force origin ci
git checkout --quiet --force --detach "$commit"
git submodule --quiet sync --recursive
git submodule --quiet update --init --recursive --force
git clean -ffdxq $keep
git submodule --quiet foreach --recursive git clean -ffdxq
ci/build.sh
MAC
}

# shellcheck disable=SC2329 # run by job
linux_job() { # in Docker: ci/linux.Dockerfile's image, tagged by its inputs' hash
  local c="$work/$name-linux" image
  command -v docker > /dev/null || { echo "ci: no docker on the PATH" >&2; return 127; }
  sync_clone "$c"
  image="ci-$name-linux:$(cat "$c/ci/linux.Dockerfile" "$c/ci/lib.sh" "$c/ci/linux-setup.sh" | git hash-object --stdin | cut -c1-12)"
  docker image inspect "$image" > /dev/null 2>&1 || docker build -t "$image" -f "$c/ci/linux.Dockerfile" "$c/ci"
  local user=--user=0 # Windows: Docker Desktop's mounts take any user's files
  [ "$os" = windows ] || user="--user=$(id -u):$(id -g)"
  MSYS_NO_PATHCONV=1 docker run --rm --cpuset-cpus=0-3 "$user" -e JOBS=4 -v "$c:/src" -w /src "$image" ci/build.sh
}

echo "ci/local.sh: ${commit:0:12} (logs: $logs)"
t_start=$(date +%s)
if [ "$os" = windows ]; then
  job build-windows here_job "$work/$name-windows" &
elif wants build-windows; then
  echo "no Windows here: build-windows not run" > "$logs/build-windows.log"
  echo "2 0" > "$logs/build-windows.status"
fi
job build-macos mac_job &
job build-linux linux_job &
wait

echo
printf '%-14s %-7s %s\n' job result time
failed=0
for j in $want; do
  read -r rc secs < "$logs/$j.status" || { rc=1 secs=0; }
  if [ "$rc" = 0 ]; then r=passed; else r=FAILED; failed=1; fi
  printf '%-14s %-7s %dm%02ds\n' "$j" "$r" $((secs / 60)) $((secs % 60))
done
total=$(($(date +%s) - t_start))
echo "${commit:0:12}: $([ $failed = 0 ] && echo 'every job passed' || echo 'FAILED') in $((total / 60))m$((total % 60))s; logs in $logs"
exit "$failed"
