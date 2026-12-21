# shellcheck shell=bash
# Sourced by ci/local.sh: how a local run is run. One of the two ci/ files the repositories share,
# with ci/common.sh, which says where they come from (ioquay's ci/) and how a copy is checked.
#
# A run tests the commit checked out (uncommitted changes are not in it: it says so). Every job
# starts at once (and waits for its lane: the queue, below), each in a clean clone of the commit,
# its submodules from their URLs as on GitHub, each at the commit's own (no fetch goes into a
# submodule's history: a commit of it that GitHub lacks fails nothing). Runs never share a folder,
# so any number of them can run at once:
#   the run    an id of its own (<UTC time>-<pid>); its logs in <ci.work>/logs/<repo>-<commit>-<id>/
#              (<job>.log, <job>.status: the exit status, the seconds it took, the seconds it was
#              queued)
#   a job      runs in a slot: a clone kept between runs with its build caches (build/, target/,
#              .ccache: the paths in $keep), so builds are incremental. The slot of job <job> is
#              <ci.work>/<repo>/<job>, or <job>.2, <job>.3, ... when another run holds that one.
#              A run holds a slot from its lease (<slot>.lock, made atomically) to the job's end;
#              a job cut short (stopped, killed) leaves it, and the next job to take it over keeps
#              its caches: the build tools (Ninja, MSBuild, cargo) take an output as built only
#              once its step completed, so a cut step runs again (--fresh empties the slots).
#   the Mac    (ci.mac, an ssh host, when this is not a Mac) the same in ~/ci-work/<repo>/; the
#              commit goes there with git push to ~/ci-work/<repo>.git, on a ref of the run's own
#              (refs/ci/<id>/<job>, deleted after), never as a copy of files; one push at a time
#              from this machine (<ci.work>/<repo>/push-mac.lock: pushes that make the same tags
#              at once fail)
#   the queue  every job but those in $light (a lint) runs in a lane of its resource, one job a lane,
#              so runs at once take turns instead of slowing each other down (a job's log starts
#              when its lane is free; ci/local.sh prints its place and its wait):
#                docker   the linux jobs; lane i is CPUs 4i..4i+3 (in $CI_DOCKER_ARGS): Docker's
#                         CPUs in lanes of 4, on Windows less the windows lanes
#                windows  the windows jobs: 2 lanes
#                mac      the mac jobs: 2 lanes, in the Mac's own queue (its ci.queue, else
#                         ~/.cache/ci-queue), so that every machine driving it takes turns
#                         with every other; from another machine the ticket is taken on the
#                         Mac when the job starts there, and its wait counts in its time
#              The order: run by run as they started, and in a run by the order of its jobs in
#              ci_init's list, which names the longest first (so that the longest job waits behind
#              no short one of its own run; ci/local.sh calls ci_job in that order, and each call
#              takes its job's ticket before it returns). `git config --global ci.lanes.<resource>
#              <n>` changes a number. The queue's folder is <ci.work>/../ci-queue (`git config
#              ci.queue`): <resource>/ticket.<run's start>.<its pid>.<place in the list> a job's
#              ticket, <resource>/lane.<i> a lane held.
#   the locks  a lease, a ticket, a lane: a folder made by mkdir (atomic) holding "<host> <pid>
#              <run> <repo> <job>", <pid> the process that took it (it lives as long as the job; a
#              ticket's: the run's). One whose process is gone is taken over, and first the job's
#              leftovers end: its containers (labelled ci.job=<run>/<job> by $CI_DOCKER_ARGS), which
#              outlive a killed docker CLI. A lock is never taken from a live job.
#   stopping   kill ci/local.sh (Ctrl-C, kill, the tool that started it): with a signal it ends its
#              own jobs (each job is a process group of its own) and their containers, and nothing
#              of another run's; killed outright (TerminateProcess on Windows), its Windows jobs end
#              with it, its containers when another job needs their lock, and its Mac jobs end by
#              themselves when their ssh session goes. Never end a job by a pattern (pkill -f
#              <slot> also matches another run's <slot>.2): stop its run.
# ci.work is `git config ci.work` (default ~/.cache/ci-work). Builds and tests run 4 at once
# (JOBS=4). A job that this machine cannot run ends SKIPPED (exit 77), which is not a pass.
#
# --affected [<base>] runs only the jobs whose inputs the commit changes since its merge base with
# <base> (default: main's upstream), as ci/local.sh's ci_changed says: for iterating; a full run
# (no --affected) is the one before a push.
#
# For ci/local.sh:
#   keep="<path>..."                    the build caches a slot keeps (set before ci_init)
#   light="<job>..."                    the jobs that take no lane (set before ci_init)
#   ci_changed <job> <base>             (a function of ci/local.sh's, for --affected) whether the
#                                       commit changes the job's inputs since <base>; ci_diff <base>
#                                       <pathspec...> says it for paths
#   ci_init "<jobs>" "<default jobs>" "$@"    [--fresh] [--affected [<base>] | <job>...]; <jobs>
#                                       longest first (the queue's order in a run); sets root name
#                                       commit run logs work queue os ssh_cmd fresh want, and moves
#                                       to the checkout
#   ci_wants <job>                      it is asked for
#   ci_job <job> linux|windows|mac <command...>
#                                       the job of GitHub's runner of that OS (CI_RUNNER_OS: need
#                                       refuses the tools that runner lacks, ci/common.sh). linux:
#                                       in a slot on this machine, in the clone (its path: $slot),
#                                       the command running Docker, every `docker run` of it with
#                                       $CI_DOCKER_ARGS (its label, its lane's CPUs; split on
#                                       spaces); windows: the same, on Windows only; mac: on this
#                                       Mac, else on ci.mac. A function ci_mac_stdin <job>, when
#                                       ci/local.sh has one, gives the first lines of the Mac's
#                                       script (secrets on ssh's stdin, never on a command line).
#                                       It takes the job's ticket before it returns, and runs the
#                                       job in the background: call it for each job in the order of
#                                       ci_init's list (the longest first)
#   wait; ci_summary                    the table (each job's time, and its wait in the queue),
#                                       and exit 0 when every job passed

ci_init() {
  local all="$1" default="$2" j
  shift 2
  ci_all="$all"
  root="$(cd "$(dirname "${BASH_SOURCE[0]}")/.." && pwd)"
  cd "$root" || exit
  name="$(git remote get-url origin 2> /dev/null || echo "$root")"
  name="$(basename "${name%.git}")"
  commit="$(git rev-parse HEAD)"
  fresh=0
  if [ "${1:-}" = --fresh ]; then fresh=1; shift; fi
  if [ "${1:-}" = --affected ]; then
    if [ $# -gt 2 ] || case " $all --fresh " in *" ${2:-} "*) [ -n "${2:-}" ] ;; *) false ;; esac; then
      echo "ci/local.sh: --affected [<base>]: a base (a commit), no job names, and --fresh before it" >&2
      exit 2
    fi
    declare -F ci_changed > /dev/null || { echo "ci/local.sh: --affected: no ci_changed in ci/local.sh" >&2; exit 2; }
    ci_affected "$all" "${2:-}"
    [ -n "$want" ] || exit 0
  else
    want="${*:-$default}"
  fi
  for j in $want; do
    case " $all " in *" $j "*) ;; *) echo "ci/local.sh: no job $j (jobs: $all)" >&2; exit 2 ;; esac
  done
  run="$(date -u +%Y%m%dT%H%M%SZ)-$$"
  work="$(git config --get ci.work || echo "$HOME/.cache/ci-work")"
  queue="$(git config --get ci.queue || echo "$(dirname "$work")/ci-queue")"
  logs="$work/logs/$name-${commit:0:12}-$run"
  mkdir -p "$logs"
  if ! git diff --quiet --ignore-submodules=dirty HEAD --; then
    echo "ci/local.sh: uncommitted changes are not in this run (it tests ${commit:0:12})" >&2
  fi
  case "$(uname -s)" in MINGW* | MSYS* | CYGWIN*) os=windows ;; Darwin) os=macos ;; *) os=linux ;; esac
  host="$(hostname)" # (the locks' owner)
  # Windows' OpenSSH (its agent holds the keys), not Git Bash's
  if [ "$os" = windows ]; then ssh_cmd=/c/Windows/System32/OpenSSH/ssh.exe; else ssh_cmd=ssh; fi
  export JOBS=4
  # every job started from here on a process group of its own (job control), so that a stopped run
  # ends its own jobs and nothing else (kill 0 would end every process of the group that started
  # ci/local.sh: another run started from the same shell too)
  set -m
  trap 'ci_stop 130' INT
  trap 'ci_stop 143' TERM
  # (a job's ticket and lane end with the job; those of a job that was killed, with the run. A slot's
  # lease is the job's own: see ci_here)
  trap 'ci_release_run "$queue"/*/*' EXIT
  echo "ci/local.sh: ${commit:0:12}, run $run, slots in $work/$name, logs in $logs"
  t_start=$(date +%s)
}

ci_wants() { case " $want " in *" $1 "*) return 0 ;; *) return 1 ;; esac; }

# ci_affected <jobs> [<base>]: want: those of <jobs> whose inputs the commit changes since its merge
# base with <base> (default: main's upstream), by ci_changed
ci_affected() {
  local j b="${2:-}" mb
  [ -n "$b" ] || b="$(git rev-parse --abbrev-ref 'main@{upstream}' 2> /dev/null || echo origin/main)"
  mb="$(git merge-base "$commit" "$b")" || { echo "ci/local.sh: no merge base with $b" >&2; exit 2; }
  want=""
  for j in $1; do
    if ci_changed "$j" "$mb"; then want="$want $j"; fi
  done
  want="${want# }"
  echo "ci/local.sh --affected: ${commit:0:12} since $b (${mb:0:12}): ${want:-no job (its inputs unchanged)}"
}

# ci_diff <base> <pathspec...>: the commit changes one of the paths since <base> (or git fails: then
# the job runs)
ci_diff() {
  local b="$1"
  shift
  ! git diff --quiet "$b" "$commit" -- "$@"
}

# ci_stop <status>: (INT, TERM) the run's jobs end: TERM to each one's process group, KILL to what
# is left after 10 s; then their containers (a docker CLI killed on Windows leaves its container
# running); then the run exits (and its locks go)
ci_stop() {
  local p left i=0
  trap '' INT TERM
  for p in $(jobs -p); do kill -TERM -- "-$p" 2> /dev/null || true; done
  while [ $i -lt 10 ]; do
    left=""
    for p in $(jobs -p); do if kill -0 -- "-$p" 2> /dev/null; then left=1; fi; done
    [ -n "$left" ] || break
    sleep 1
    i=$((i + 1))
  done
  for p in $(jobs -p); do kill -KILL -- "-$p" 2> /dev/null || true; done
  ci_end_containers "$run/"
  exit "$1"
}

# ci_end_containers <run>/<job> | <run>/: removes that job's containers (every job's of that run)
ci_end_containers() {
  local id l
  command -v docker > /dev/null 2>&1 || return 0
  docker ps --filter label=ci.job --format '{{.ID}} {{.Label "ci.job"}}' 2> /dev/null | while read -r id l; do
    case "$1" in
    */) case "$l" in "$1"*) ;; *) continue ;; esac ;;
    *) [ "$l" = "$1" ] || continue ;;
    esac
    echo "ci: the container $id of $l, a job that is gone: removed" >&2
    docker rm -f "$id" > /dev/null 2>&1 || true
  done
}

# ci_take <lock> [<job>]: the lock for this run's job (its process: this one), or a failure while
# another holds it; a stale one (ci_stale) is taken over.
# (ci_take, ci_stale, ci_end_containers, ci_lease and ci_sync are the Mac's too, sent there as they
# are: bash 3.2.)
ci_take() {
  local me
  # (this process: bash 3.2 has no BASHPID, and $$ is the script's; a sh exec'd from a command
  # substitution has this process for its parent)
  # shellcheck disable=SC2016 # (sh's)
  me="$host ${BASHPID:-$(exec sh -c 'echo "$PPID"')} $run $name ${2:--}"
  mkdir "$1" 2> /dev/null || { ci_stale "$1" && mkdir "$1" 2> /dev/null; } || return 1
  echo "$me" > "$1/owner"
}

# ci_stale <lock>: its holder is gone (no process of its pid on this host), or it has had no owner
# for over a minute (its maker was killed); then the job's containers end and it is removed, as it
# was seen and by one process at a time (<lock>.reap), so that two never take it over at once.
# Another host's is never stale. (Polled for every ticket ahead in the queue: a live holder costs
# no process, builtins only.)
ci_stale() {
  local o="" h pid r jb
  read -r o 2> /dev/null < "$1/owner" || o=""
  if [ -n "$o" ]; then
    read -r h pid r _ jb <<< "$o"
    if [ "$h" != "$host" ] || kill -0 "$pid" 2> /dev/null; then return 1; fi
  elif [ -z "$(find "$1" -maxdepth 0 -mmin +1 2> /dev/null)" ]; then
    return 1
  fi
  # (a .reap left by a killed process goes after a minute)
  [ -z "$(find "$1.reap" -maxdepth 0 -mmin +1 2> /dev/null)" ] || rmdir "$1.reap" 2> /dev/null || true
  mkdir "$1.reap" 2> /dev/null || return 1
  if [ "$(cat "$1/owner" 2> /dev/null)" = "$o" ] && { [ -n "$o" ] || [ -n "$(find "$1" -maxdepth 0 -mmin +1 2> /dev/null)" ]; }; then
    if [ -n "$o" ] && [ "${jb:--}" != - ]; then ci_end_containers "$r/$jb"; fi
    rm -rf "$1"
  fi
  rmdir "$1.reap"
}

# ci_lease <dir>: the first slot of <dir> (<dir>, <dir>.2, ...) no other run holds, leased to this
# job (<dir>'s name; its lock: <slot>.lock): $slot. A slot taken over from a job that was killed
# keeps its caches (see the top)
ci_lease() {
  local n=1 s
  mkdir -p "$(dirname "$1")"
  while :; do
    s="$1"
    [ "$n" = 1 ] || s="$1.$n"
    if ci_take "$s.lock" "${1##*/}"; then
      slot="$s"
      return 0
    fi
    n=$((n + 1))
  done
}

# ci_release_run <lock...>: those this run still holds
ci_release_run() {
  local l
  for l in "$@"; do
    if [ -f "$l/owner" ] && [ "$(cut -d' ' -f3 < "$l/owner")" = "$run" ]; then rm -rf "$l"; fi
  done
}

# ci_lanes <resource>: its number of lanes (see the top)
ci_lanes() {
  local n
  if n="$(git config --get "ci.lanes.$1")"; then
    if [ "$n" -ge 1 ] 2> /dev/null; then
      echo "$n"
      return
    fi
    echo "ci/local.sh: ci.lanes.$1 is $n, not a number of lanes: the default instead" >&2
  fi
  case "$1" in
  docker)
    n="$(docker info --format '{{.NCPU}}' 2> /dev/null)" && [ "$n" -ge 4 ] 2> /dev/null || n=4
    n=$((n / 4))
    [ "$os" != windows ] || n=$((n - $(ci_lanes windows)))
    echo $((n < 1 ? 1 : n))
    ;;
  *) echo 2 ;;
  esac
}

# ci_rank <job>: its place in ci_init's list of jobs (1: the longest)
ci_rank() {
  local n=0 k
  for k in $ci_all; do
    n=$((n + 1))
    if [ "$k" = "$1" ]; then
      echo "$n"
      return
    fi
  done
  echo "$n"
}

# ci_ticket <job> <resource>: the job's ticket in the queue of <resource>: $ticket. Its name orders
# it: <run's start>.<its pid>.<the job's place in ci_init's list>, in digits of fixed widths (the
# same order in any locale)
ci_ticket() {
  local d="${run%%-*}"
  mkdir -p "$queue/$2"
  ticket="$queue/$2/ticket.${d//[TZ]/}.$(printf %010d "${run##*-}").$(printf %03d "$(ci_rank "$1")")"
  ci_take "$ticket" "$1" || { echo "ci/local.sh: $ticket is taken: two jobs $1 in one run" >&2; exit 2; }
}

# ci_lane <job> <resource>: a lane of <resource> for the job (its ticket: $ticket), after the tickets
# before its own; sets lane (its folder), and cpus for docker
ci_lane() {
  local j="$1" q="$queue/$2" lanes key="${ticket##*/ticket.}" t ahead said="" t0 i
  lanes="$(ci_lanes "$2")"
  t0=$(date +%s)
  while :; do
    ahead=0
    for t in "$q"/ticket.*; do
      case "$t" in *.reap) continue ;; esac
      if [ -d "$t" ] && [[ "${t##*/ticket.}" < "$key" ]] && ! ci_stale "$t"; then ahead=$((ahead + 1)); fi
    done
    [ "$ahead" -ge "$lanes" ] || break
    if [ "$ahead" != "$said" ]; then
      echo "  $j: waiting for a $2 lane: place $((ahead - lanes + 1)) in the queue, $(($(date +%s) - t0))s so far"
      said="$ahead"
    fi
    sleep 3
  done
  i=0
  until ci_take "$q/lane.$i" "$j"; do
    i=$(((i + 1) % lanes))
    if [ "$i" = 0 ]; then
      [ -n "$said" ] || echo "  $j: its turn, but every $2 lane is still held: waiting for one"
      said=lanes
      sleep 1
    fi
  done
  lane="$q/lane.$i"
  if [ "$2" = docker ]; then cpus="$((4 * i))-$((4 * i + 3))"; fi
}

# ci_sync <clone> <repository> <ref>: the run's commit in <clone>, clean but for the paths in $keep;
# its submodules at the commit's own, fetched without going into their history (a submodule's
# commit that a commit of the history pins and its URL lacks, "not our ref", fails nothing)
ci_sync() {
  local c="$1" k
  set -- "$2" "$3"
  [ -d "$c/.git" ] || git clone --quiet --no-checkout "$1" "$c"
  git -C "$c" config core.autocrlf false
  # Mirror tags in this dedicated slot. --tags alone keeps deleted tags in git describe.
  git -C "$c" fetch --quiet --force --prune --recurse-submodules=no "$1" "$2" '+refs/tags/*:refs/tags/*'
  git -C "$c" checkout --quiet --force --detach "$commit"
  git -C "$c" submodule --quiet sync --recursive
  # (the fetches that the update makes in the submodules, and theirs: none goes into its own
  # submodules)
  git -C "$c" -c fetch.recurseSubmodules=false submodule --quiet update --init --recursive --force
  set --
  # shellcheck disable=SC2154 # set by ci/local.sh
  for k in $keep; do set -- "$@" -e "$k"; done
  # (Git Bash would make an argument /build a Windows path, C:/Program Files/Git/build: no
  # conversion, or git clean removes the caches)
  MSYS_NO_PATHCONV=1 git -C "$c" clean -ffdxq "$@"
  git -C "$c" submodule --quiet foreach --recursive git clean -ffdxq
}

# ci_here <job> <command...>: the command in the job's slot here. The lease ends when the job does
# (passed or failed); a job cut short (TERM, INT, KILL) leaves it, to its dead process: the next job
# takes the slot over
ci_here() {
  local j="$1"
  shift
  ci_lease "$work/$name/$j"
  # shellcheck disable=SC2064 # the slot now
  trap "rm -rf '$slot.lock'" EXIT
  trap 'trap - EXIT; exit 143' TERM INT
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
  # Mirror tags in the Mac's dedicated CI repository too, one push at a time (two that make
  # the same tags at once fail). Only the tags have a wildcard refspec.
  local lock="$work/$name/push-mac.lock" rc=0
  mkdir -p "$work/$name"
  until ci_take "$lock"; do sleep 1; done
  {
    "$ssh_cmd" -o BatchMode=yes "$mac" "mkdir -p ci-work && { [ -d ci-work/$name.git ] || git init --quiet --bare ci-work/$name.git; }" &&
      GIT_SSH_COMMAND="$ssh_cmd" git push --quiet --force --prune "$mac:ci-work/$name.git" "$commit:$ref" '+refs/tags/*:refs/tags/*'
  } || rc=$?
  rm -rf "$lock"
  [ "$rc" = 0 ] || return "$rc"
  {
    if declare -F ci_mac_stdin > /dev/null; then ci_mac_stdin "$j"; fi
    cat << 'MAC'
set -euo pipefail
export PATH="$HOME/.cargo/bin:/opt/homebrew/bin:/usr/local/bin:$PATH" JOBS=4 CI_RUNNER_OS=macos
# the job ends with its run: when this ssh session is gone (the run was stopped or killed on the
# other side), TERM to the job's processes (this shell's process group), KILL to what is left
trap 'exit 143' TERM
(
  trap '' TERM
  while ps -p "$PPID" > /dev/null 2>&1 && kill -0 $$ 2> /dev/null; do sleep 2; done
  if kill -0 $$ 2> /dev/null; then
    kill -TERM 0
    sleep 10
    kill -KILL 0
  fi
) < /dev/null > /dev/null 2>&1 &
MAC
    local queued=1
    case " ${light:-} " in *" $j "*) queued=0 ;; esac
    declare -p name commit run fresh keep j ref ci_all queued
    declare -f ci_take ci_stale ci_end_containers ci_lease ci_sync ci_release_run ci_lanes ci_rank ci_ticket ci_lane
    cat << 'MAC'
host="$(hostname)" os=macos ticket="" lane=""
queue="$(git config --get ci.queue || echo "$(dirname "$(git config --get ci.work || echo "$HOME/.cache/ci-work")")/ci-queue")"
# (as ci_here's: a job cut short leaves its lease, for the next to take over; cut short too: a
# job whose session went, which may have ended on a write to it, SIGPIPE. Its ticket and lane end
# with it)
trap 'ci_release_run "$lane" "$ticket"; if [ -n "${slot:-}" ] && ps -p "$PPID" > /dev/null 2>&1; then rm -rf "$slot.lock"; fi; git --git-dir="$HOME/ci-work/$name.git" update-ref -d "$ref"' EXIT
trap 'trap - EXIT; ci_release_run "$lane" "$ticket"; git --git-dir="$HOME/ci-work/$name.git" update-ref -d "$ref"; exit 143' TERM
if [ "$queued" = 1 ]; then
  ci_ticket "$j" mac
  ci_lane "$j" mac
  echo "  $j: on mac lane ${lane##*.}"
fi
ci_lease "$HOME/ci-work/$name/$j"
[ "$fresh" = 0 ] || rm -rf "$slot"
ci_sync "$slot" "$HOME/ci-work/$name.git" "$ref"
cd "$slot"
MAC
    printf '%q ' "$@"
    echo
  } | "$ssh_cmd" -o BatchMode=yes "$mac" bash -s
}

# ci_job <job> linux|windows|mac <command...>: see the top; takes the job's ticket at once, then
# runs the job in the background (a process group of its own)
ci_job() {
  local j="$1" where="$2" res="" ticket=""
  shift 2
  ci_wants "$j" || return 0
  case "$where:$os" in linux:*) res=docker ;; windows:windows) res=windows ;; mac:macos) res=mac ;; esac
  case " ${light:-} " in *" $j "*) res="" ;; esac
  [ -z "$res" ] || ci_ticket "$j" "$res"
  # (stdin: nothing. With job control on, a background job keeps the terminal's, and an ssh of it
  # reading a terminal from a background process group would stop on SIGTTIN)
  ci_job_run "$j" "$where" "$res" "$@" < /dev/null &
}

# ci_job_run <job> <where> <resource or ""> <command...>: (ci_job's background) the job: its lane,
# its slot, its log and its status
ci_job_run() {
  local j="$1" where="$2" res="$3" t0 rc=0 waited=0 lane="" cpus=""
  shift 3
  t0=$(date +%s)
  if [ -n "$res" ]; then
    ci_lane "$j" "$res"
    waited=$(($(date +%s) - t0))
    t0=$(date +%s)
  fi
  export CI_DOCKER_ARGS="--label=ci.job=$run/$j${cpus:+ --cpuset-cpus=$cpus}"
  echo "  $j: started${lane:+ on $res lane ${lane##*.}${cpus:+ (CPUs $cpus)}, ${waited}s queued} ($logs/$j.log)"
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
  [ -z "$res" ] || ci_release_run "$lane" "$ticket"
  echo "$rc $(($(date +%s) - t0)) $waited" > "$logs/$j.status"
  case "$rc" in 0) echo "  $j: passed" ;; 77) echo "  $j: SKIPPED (see its log)" ;; *) echo "  $j: FAILED (exit $rc)" ;; esac
}

ci_summary() {
  local j rc secs waited r failed=0 total
  echo
  printf '%-18s %-8s %-8s %s\n' job result time queued
  for j in $want; do
    read -r rc secs waited < "$logs/$j.status" || { rc=1 secs=0 waited=0; }
    case "$rc" in 0) r=passed ;; 77) r=SKIPPED failed=1 ;; *) r=FAILED failed=1 ;; esac
    printf '%-18s %-8s %-8s %dm%02ds\n' "$j" "$r" "$((secs / 60))m$(printf %02d $((secs % 60)))s" $((waited / 60)) $((waited % 60))
  done
  total=$(($(date +%s) - t_start))
  echo "${commit:0:12}: $([ $failed = 0 ] && echo 'every job passed' || echo 'NOT every job passed') in $((total / 60))m$((total % 60))s; logs in $logs"
  exit "$failed"
}
