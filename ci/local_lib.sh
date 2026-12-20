# shellcheck shell=bash
# Sourced by ci/local.sh: how a local run is run. One of the two ci/ files the repositories share,
# with ci/common.sh, which says where they come from (ioquay's ci/) and how a copy is checked.
#
# A run tests the commit checked out (uncommitted changes are not in it: it says so). Every job
# runs at once, each in a clean clone of the commit, its submodules from their URLs as on GitHub.
# Runs never share a folder, so any number of them can run at once:
#   the run    an id of its own (<UTC time>-<pid>); its logs in <ci.work>/logs/<repo>-<commit>-<id>/
#              (<job>.log, <job>.status: the exit status and the seconds it took)
#   a job      runs in a slot: a clone kept between runs with its build caches (build/, target/,
#              .ccache: the paths in $keep), so builds are incremental. The slot of job <job> is
#              <ci.work>/<repo>/<job>, or <job>.2, <job>.3, ... when another run holds that one.
#              A run holds a slot from its lease (<slot>.lock, made atomically, naming the run) to
#              the job's end; a lease whose run is gone (no process of its pid on its host) is taken
#              over. --fresh empties the slot first.
#   the Mac    (ci.mac, an ssh host, when this is not a Mac) the same in ~/ci-work/<repo>/; the
#              commit goes there with git push to ~/ci-work/<repo>.git, on a ref of the run's own
#              (refs/ci/<id>/<job>, deleted after), never as a copy of files; one push at a time
#              from this machine (<ci.work>/<repo>/push-mac.lock: pushes that make the same tags
#              at once fail)
# ci.work is `git config ci.work` (default ~/.cache/ci-work). Builds and tests run 4 at once
# (JOBS=4). A job that this machine cannot run ends SKIPPED (exit 77), which is not a pass.
#
# For ci/local.sh:
#   keep="<path>..."                    the build caches a slot keeps (set before ci_init)
#   ci_init "<jobs>" "<default jobs>" "$@"    [--fresh] [<job>...]; sets root name commit run logs
#                                       work os ssh_cmd fresh want, and moves to the checkout
#   ci_wants <job>                      it is asked for
#   ci_job <job> linux|windows|mac <command...> &
#                                       the job of GitHub's runner of that OS (CI_RUNNER_OS: need
#                                       refuses the tools that runner lacks, ci/common.sh). linux:
#                                       in a slot on this machine, in the clone (its path: $slot),
#                                       the command running Docker; windows: the same, on Windows
#                                       only; mac: on this Mac, else on ci.mac. A function
#                                       ci_mac_stdin <job>, when ci/local.sh has one, gives the first
#                                       lines of the Mac's script (secrets on ssh's stdin, never on a
#                                       command line)
#   wait; ci_summary                    the table, and exit 0 when every job passed

ci_init() {
  local all="$1" default="$2" j
  shift 2
  root="$(cd "$(dirname "${BASH_SOURCE[0]}")/.." && pwd)"
  cd "$root" || exit
  name="$(git remote get-url origin 2> /dev/null || echo "$root")"
  name="$(basename "${name%.git}")"
  commit="$(git rev-parse HEAD)"
  fresh=0
  if [ "${1:-}" = --fresh ]; then fresh=1; shift; fi
  want="${*:-$default}"
  for j in $want; do
    case " $all " in *" $j "*) ;; *) echo "ci/local.sh: no job $j (jobs: $all)" >&2; exit 2 ;; esac
  done
  run="$(date -u +%Y%m%dT%H%M%SZ)-$$"
  work="$(git config --get ci.work || echo "$HOME/.cache/ci-work")"
  logs="$work/logs/$name-${commit:0:12}-$run"
  mkdir -p "$logs"
  if ! git diff --quiet --ignore-submodules=dirty HEAD --; then
    echo "ci/local.sh: uncommitted changes are not in this run (it tests ${commit:0:12})" >&2
  fi
  case "$(uname -s)" in MINGW* | MSYS* | CYGWIN*) os=windows ;; Darwin) os=macos ;; *) os=linux ;; esac
  # Windows' OpenSSH (its agent holds the keys), not Git Bash's
  if [ "$os" = windows ]; then ssh_cmd=/c/Windows/System32/OpenSSH/ssh.exe; else ssh_cmd=ssh; fi
  export JOBS=4
  trap 'kill 0 2> /dev/null' INT TERM
  # (a job's lease ends with the job; one left by a job that was killed ends with the run)
  trap 'ci_release_run "$work/$name"' EXIT
  echo "ci/local.sh: ${commit:0:12}, run $run, slots in $work/$name, logs in $logs"
  t_start=$(date +%s)
}

ci_wants() { case " $want " in *" $1 "*) return 0 ;; *) return 1 ;; esac; }

# ci_take <lock>: the lock for this run, or a failure while another run holds it. A lock is a
# folder made by mkdir (atomic) holding "<host> <pid> <run>"; one whose run is gone (no process of
# its pid on its host) is taken over; one being made (no owner yet) or another host's is not.
# (ci_take, ci_lease and ci_sync are the Mac's too, sent there as they are: bash 3.2.)
ci_take() {
  local host pid
  if mkdir "$1" 2> /dev/null; then
    echo "$(hostname) $$ $run" > "$1/owner"
    return 0
  fi
  if read -r host pid _ 2> /dev/null < "$1/owner" && [ "$host" = "$(hostname)" ] && ! kill -0 "$pid" 2> /dev/null; then
    rm -rf "$1"
    ci_take "$1"
    return
  fi
  return 1
}

# ci_lease <dir>: the first slot of <dir> (<dir>, <dir>.2, ...) no other run holds, leased to this
# one (its lock: <slot>.lock): $slot
ci_lease() {
  local n=1 s
  mkdir -p "$(dirname "$1")"
  while :; do
    s="$1"
    [ "$n" = 1 ] || s="$1.$n"
    if ci_take "$s.lock"; then
      slot="$s"
      return 0
    fi
    n=$((n + 1))
  done
}

# ci_release_run <dir>: the leases this run still holds in <dir>
ci_release_run() {
  local l
  for l in "$1"/*.lock; do
    if [ -f "$l/owner" ] && [ "$(cut -d' ' -f3 < "$l/owner")" = "$run" ]; then rm -rf "$l"; fi
  done
}

# ci_sync <clone> <repository> <ref>: the run's commit in <clone>, clean but for the paths in $keep
ci_sync() {
  local c="$1" k
  set -- "$2" "$3"
  [ -d "$c/.git" ] || git clone --quiet --no-checkout "$1" "$c"
  git -C "$c" config core.autocrlf false
  git -C "$c" fetch --quiet --force --tags "$1" "$2"
  git -C "$c" checkout --quiet --force --detach "$commit"
  git -C "$c" submodule --quiet sync --recursive
  git -C "$c" submodule --quiet update --init --recursive --force
  set --
  # shellcheck disable=SC2154 # set by ci/local.sh
  for k in $keep; do set -- "$@" -e "$k"; done
  # (Git Bash would make an argument /build a Windows path, C:/Program Files/Git/build: no
  # conversion, or git clean removes the caches)
  MSYS_NO_PATHCONV=1 git -C "$c" clean -ffdxq "$@"
  git -C "$c" submodule --quiet foreach --recursive git clean -ffdxq
}

# ci_here <job> <command...>: the command in the job's slot here
ci_here() {
  local j="$1"
  shift
  ci_lease "$work/$name/$j"
  # shellcheck disable=SC2064 # the slot now
  trap "rm -rf '$slot.lock'" EXIT
  [ "$fresh" = 0 ] || rm -rf "$slot"
  ci_sync "$slot" "$root" "$commit"
  cd "$slot" || exit
  "$@"
}

# ci_mac <job> <command...>: the command in the job's slot on this Mac, else on ci.mac
ci_mac() {
  local j="$1" mac ref="refs/ci/$run/$1"
  shift
  if [ "$os" = macos ]; then
    ci_here "$j" "$@"
    return
  fi
  mac="$(git config --get ci.mac)" || { echo "no Mac: set one with git config ci.mac <ssh host>" >&2; return 77; }
  # the commit and the tags to the Mac's repository, one push at a time (two that make the same
  # tags at once fail)
  local lock="$work/$name/push-mac.lock" rc=0
  mkdir -p "$work/$name"
  until ci_take "$lock"; do sleep 1; done
  {
    "$ssh_cmd" -o BatchMode=yes "$mac" "mkdir -p ci-work && { [ -d ci-work/$name.git ] || git init --quiet --bare ci-work/$name.git; }" &&
      GIT_SSH_COMMAND="$ssh_cmd" git push --quiet --force "$mac:ci-work/$name.git" "$commit:$ref" '+refs/tags/*:refs/tags/*'
  } || rc=$?
  rm -rf "$lock"
  [ "$rc" = 0 ] || return "$rc"
  {
    if declare -F ci_mac_stdin > /dev/null; then ci_mac_stdin "$j"; fi
    cat << 'MAC'
set -euo pipefail
export PATH="$HOME/.cargo/bin:/opt/homebrew/bin:/usr/local/bin:$PATH" JOBS=4 CI_RUNNER_OS=macos
MAC
    declare -p name commit run fresh keep j ref
    declare -f ci_take ci_lease ci_sync
    cat << 'MAC'
ci_lease "$HOME/ci-work/$name/$j"
trap 'rm -rf "$slot.lock"; git --git-dir="$HOME/ci-work/$name.git" update-ref -d "$ref"' EXIT
[ "$fresh" = 0 ] || rm -rf "$slot"
ci_sync "$slot" "$HOME/ci-work/$name.git" "$ref"
cd "$slot"
MAC
    printf '%q ' "$@"
    echo
  } | "$ssh_cmd" -o BatchMode=yes "$mac" bash -s
}

# ci_job <job> linux|windows|mac <command...>: see the top; run it in the background
ci_job() {
  local j="$1" where="$2" t0 rc=0
  shift 2
  ci_wants "$j" || return 0
  t0=$(date +%s)
  echo "  $j: started ($logs/$j.log)"
  # in a subshell in the background, waited for: set -e stays on in it (a `cmd || rc=$?` would turn
  # it off); a ( ) subshell, so that its EXIT trap (the slot's lease) runs: an asynchronous `case`
  # does not run one
  (
    case "$where" in
    linux)
      export CI_RUNNER_OS=linux
      ci_here "$j" "$@"
      ;;
    windows)
      [ "$os" = windows ] || { echo "no Windows here: $j not run"; exit 77; }
      export CI_RUNNER_OS=windows
      ci_here "$j" "$@"
      ;;
    mac)
      export CI_RUNNER_OS=macos
      ci_mac "$j" "$@"
      ;;
    *) echo "ci_job: no runner $where (linux, windows, mac)"; exit 2 ;;
    esac
  ) > "$logs/$j.log" 2>&1 &
  wait $! || rc=$?
  echo "$rc $(($(date +%s) - t0))" > "$logs/$j.status"
  case "$rc" in 0) echo "  $j: passed" ;; 77) echo "  $j: SKIPPED (see its log)" ;; *) echo "  $j: FAILED (exit $rc)" ;; esac
}

ci_summary() {
  local j rc secs r failed=0 total
  echo
  printf '%-18s %-8s %s\n' job result time
  for j in $want; do
    read -r rc secs < "$logs/$j.status" || { rc=1 secs=0; }
    case "$rc" in 0) r=passed ;; 77) r=SKIPPED failed=1 ;; *) r=FAILED failed=1 ;; esac
    printf '%-18s %-8s %dm%02ds\n' "$j" "$r" $((secs / 60)) $((secs % 60))
  done
  total=$(($(date +%s) - t_start))
  echo "${commit:0:12}: $([ $failed = 0 ] && echo 'every job passed' || echo 'NOT every job passed') in $((total / 60))m$((total % 60))s; logs in $logs"
  exit "$failed"
}
