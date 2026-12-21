#!/usr/bin/env bash
# The local runs' library, ci/local_lib.sh, with two runs at once: on a repository of its own (in a
# temporary folder) whose ci/local.sh has three jobs that only wait (long, mid, short), with a
# docker of its own (a container is a file; it outlives its CLI when the CLI is killed, as on
# Windows), its own ci.work and queue. Checks:
#   order      two runs, one lane: run by run as they started, in a run the longest job first
#   stop       two runs started from one shell, TERM to the first: its jobs and its containers
#              end, its slots' leases stay (cut short: taken over by the next); the
#              second's jobs run on and pass (it shares the first's process group); the two never
#              held one slot
#   killed     a run killed outright (KILL to its processes, as TerminateProcess) with its
#              container left: the next run takes over its lane and its slot, ends that container
#              first and keeps the slot's caches (the build tools redo a cut step); a slot always
#              keeps its caches
#   submodule  a slot synced to a commit whose history pins a submodule commit its URL lacks
#              ("not our ref") passes, its submodule at the commit's own
#   tags       deleting a tag in the source changes git describe in a reused slot as in a new one
# Usage: ci/local_lib_test.sh
. "$(dirname "$0")/lib.sh"
need git
lib="$(pwd)/ci/local_lib.sh"
tp="$(mktemp -d)"
t="$(cd "$tp" && { pwd -W 2> /dev/null || pwd; })" # (Windows: C:/..., for git; $tp for the PATH)
cleanup() {
  local f
  # (the containers' processes left by the runs that were killed)
  for f in "$t"/pids/*; do
    # shellcheck disable=SC2046 # (two pids)
    if [ -f "$f" ]; then kill -KILL $(cat "$f") 2> /dev/null || true; fi
  done
  [ -n "${CI_TEST_KEEP:-}" ] || rm -rf "$t"
}
trap cleanup EXIT
mkdir -p "$t/bin" "$t/docker" "$t/pids" "$t/logs"
fails=0
check() { # <what> <command...>
  local what="$1"
  shift
  if "$@"; then echo "ok    $what"; else echo "FAIL  $what"; fails=$((fails + 1)); fi
}

# the docker: `run [--label=ci.job=<l>] [--cpuset-cpus=<c>] <seconds>` makes a container (a file
# c.<id> holding its label) for <seconds>; a TERM ends the CLI only (the container stays, as on
# Windows); ps, rm -f, info as ci/local_lib.sh calls them; rm writes "<id> <label>" to removed
cat > "$t/bin/docker" << 'EOF'
#!/usr/bin/env bash
d="$CI_TEST_DIR/docker"
case "$1" in
info) echo 8 ;;
ps) for f in "$d"/c.*; do [ -f "$f" ] && echo "${f##*/c.} $(cat "$f")"; done ;;
rm)
  shift 2
  for id; do
    echo "$id $(cat "$d/c.$id" 2> /dev/null)" >> "$d/removed"
    rm -f "$d/c.$id"
  done
  ;;
run)
  shift
  l=""
  while [ $# -gt 1 ]; do case "$1" in --label=ci.job=*) l="${1#--label=ci.job=}" ;; esac; shift; done
  id="$$$RANDOM"
  echo "$l" > "$d/c.$id"
  trap 'exit 143' TERM
  sleep "$1" &
  echo "$$ $!" > "$CI_TEST_DIR/pids/$id"
  wait $!
  rm -f "$d/c.$id"
  ;;
esac
EOF
chmod +x "$t/bin/docker"
export PATH="$tp/bin:$PATH" CI_TEST_DIR="$t"
# this folder's ci.work and queue, lanes as each check sets them; commits by anyone; file URLs
export GIT_CONFIG_COUNT=7 GIT_CONFIG_KEY_0=ci.work GIT_CONFIG_VALUE_0="$t/work" \
  GIT_CONFIG_KEY_1=ci.queue GIT_CONFIG_VALUE_1="$t/queue" GIT_CONFIG_KEY_2=ci.lanes.docker \
  GIT_CONFIG_VALUE_2=1 GIT_CONFIG_KEY_3=user.name GIT_CONFIG_VALUE_3=ci GIT_CONFIG_KEY_4=user.email \
  GIT_CONFIG_VALUE_4=ci@localhost GIT_CONFIG_KEY_5=protocol.file.allow GIT_CONFIG_VALUE_5=always \
  GIT_CONFIG_KEY_6=core.autocrlf GIT_CONFIG_VALUE_6=false
lanes() { export GIT_CONFIG_VALUE_2="$1"; }

# the submodule: x1, x2 on its URL; y only in a clone that is gone
git init --quiet "$t/sub"
git -C "$t/sub" commit --quiet --allow-empty -m x1
git clone --quiet "$t/sub" "$t/sub-y"
git -C "$t/sub-y" commit --quiet --allow-empty -m y
y="$(git -C "$t/sub-y" rev-parse HEAD)"
rm -rf "$t/sub-y"
git -C "$t/sub" commit --quiet --allow-empty -m x2
x2="$(git -C "$t/sub" rev-parse HEAD)"
git -C "$t/sub" reset --quiet --hard HEAD~1
git -C "$t/sub" branch --quiet x2 "$x2"

# the repository: ci/ (this library), sub at x1
r="$t/repo"
git init --quiet "$r"
mkdir "$r/ci"
cp "$lib" "$r/ci/local_lib.sh"
cat > "$r/ci/local.sh" << 'EOF'
#!/usr/bin/env bash
set -euo pipefail
. "$(dirname "$0")/local_lib.sh"
keep="/cache"
ci_init "long mid short" "long mid short" "$@"
waits() { # <job>: a container for CI_TEST_<job> seconds; its start (with the slot's cache/: the
  # runs that used the slot) and end in $CI_TEST_DIR/logs/<tag>
  local s
  s="$(eval echo "\${CI_TEST_$1:-1}")"
  mkdir -p cache
  echo "start $1 $(date +%s) $slot $(git -C sub rev-parse HEAD) $(ls cache | tr '\n' ,)" >> "$CI_TEST_DIR/logs/$CI_TEST_TAG"
  touch "cache/$CI_TEST_TAG"
  # shellcheck disable=SC2086 # (split on spaces)
  docker run $CI_DOCKER_ARGS "$s"
  echo "end $1 $(date +%s)" >> "$CI_TEST_DIR/logs/$CI_TEST_TAG"
}
ci_job long linux waits long
ci_job mid linux waits mid
ci_job short linux waits short
wait
ci_summary
EOF
chmod +x "$r/ci/local.sh"
git -C "$r" submodule --quiet add "$t/sub" sub
git -C "$r" add -A
git -C "$r" commit --quiet -m a

(
  # shellcheck source=ci/local_lib.sh
  . "$lib"
  # shellcheck disable=SC2034 # used by ci_sync
  keep=""
  commit="$(git -C "$r" rev-parse HEAD)"
  git -C "$r" tag v2-temporary
  ci_sync "$t/reused" "$r" "$commit"
  test "$(git -C "$t/reused" describe --tags --always)" = v2-temporary
  git -C "$r" tag -d v2-temporary > /dev/null
  ci_sync "$t/reused" "$r" "$commit"
  ci_sync "$t/new" "$r" "$commit"
  test "$(git -C "$t/reused" describe --tags --always)" = "$(git -C "$t/new" describe --tags --always)"
)
echo 'ok    tags: a deleted version is gone from the reused slot'

# local.sh <tag> [args...]: a run in the background, its output in logs/<tag>.out; pid: $!
start() {
  local tag="$1"
  shift
  CI_TEST_TAG="$tag" "$r/ci/local.sh" "$@" > "$t/logs/$tag.out" 2>&1 &
}
started() { # <tag> <n>: n of its jobs started
  [ "$(cat "$t/logs/$1" 2> /dev/null | grep -c "^start")" -ge "$2" ]
}
until_() { # <seconds> <command...>: the command true within the time
  local n=$(($1 * 5))
  shift
  until "$@"; do
    n=$((n - 1))
    [ $n -gt 0 ] || return 1
    sleep 0.2
  done
}
containers() { set -- "$t"/docker/c.*; [ -e "$1" ]; } # some container runs
no_containers() { ! containers; }
leases() { # <job...>: their first slots' leases are held
  local j
  for j; do [ -d "$t/work/repo/$j.lock" ] || return 1; done
}
has_cache() { case ",$(awk '$1 == "start" {print $6}' "$t/logs/$1")" in *",$2,"*) ;; *) return 1 ;; esac; } # <tag> <tag2>: tag's first job saw tag2's cache
order_of() { awk '$1 == "start" {print $2}' "$t/logs/$1" | tr '\n' ' '; } # <tag>

echo "== order"
o1_tickets() { set -- "$t"/queue/docker/ticket.*; [ -e "$1" ] && [ $# -ge 3 ]; } # o1 took its three tickets
lanes 1
start o1
until_ 30 o1_tickets || echo "(o1 took no tickets)"
start o2
wait || true
check "a run: its longest job first (long mid short): $(order_of o1)" [ "$(order_of o1)" = "long mid short " ]
check "a slot keeps its caches: o2's long saw o1's ($(awk '$2 == "long" {print $6}' "$t/logs/o2"))" \
  [ "$(awk '$2 == "long" {print $6}' "$t/logs/o2")" = "o1," ]
check "the second run after the first (every o2 start after the last o1 end)" \
  [ "$(awk '$1 == "start" {print $3}' "$t/logs/o2" | sort -n | head -n 1)" -ge "$(awk '$1 == "end" {print $3}' "$t/logs/o1" | sort -n | tail -n 1)" ]

echo "== stop"
lanes 3
CI_TEST_long=60 CI_TEST_mid=60 CI_TEST_short=60 start s1
s1=$!
until_ 60 started s1 3 || echo "(s1 did not start its three jobs)"
lanes 6
CI_TEST_long=4 CI_TEST_mid=4 CI_TEST_short=4 start s2
s2=$!
until_ 60 started s2 3 || echo "(s2 did not start its three jobs)"
kill -TERM "$s1" || true
rc1=0
wait "$s1" || rc1=$?
rc2=0
wait "$s2" || rc2=$?
check "the stopped run ends 143 (it did $rc1)" [ "$rc1" = 143 ]
check "the other run passes (exit $rc2)" [ "$rc2" = 0 ]
check "the stopped run's leases left to its dead jobs (for the next to take over)" leases long mid short
check "the stopped run's three containers removed" [ "$(grep -c " .*-$s1/" "$t/docker/removed" 2> /dev/null)" = 3 ]
check "none of the other run's removed" [ "$(grep -c " .*-$s2/" "$t/docker/removed" 2> /dev/null)" = 0 ]
check "no container left" no_containers
check "the two runs in their own slots ($(awk '$1 == "start" {print $4}' "$t/logs/s1" "$t/logs/s2" | sort | uniq -d | tr '\n' ' '))" \
  [ -z "$(awk '$1 == "start" {print $4}' "$t/logs/s1" "$t/logs/s2" | sort | uniq -d)" ]

echo "== killed"
lanes 1
CI_TEST_long=60 start k1 long
k1=$!
until_ 60 started k1 1 || echo "(k1 did not start)"
# every process of the run but the container (the lane's and the lease's holders, the run's shell)
for f in "$t"/queue/docker/lane.* "$t"/work/repo/long.lock; do kill -KILL "$(cut -d' ' -f2 < "$f/owner")" 2> /dev/null || true; done
kill -KILL "$k1" 2> /dev/null || true
wait "$k1" 2> /dev/null || true
check "the stopped run's slot taken over with its caches ($(awk '$1 == "start" {print $6}' "$t/logs/k1"))" \
  has_cache k1 s1
check "its container left running" containers
start k2 long
k2=$!
rc=0
wait "$k2" || rc=$?
check "the next run passes (exit $rc)" [ "$rc" = 0 ]
check "the killed run's slot taken over with its caches ($(awk '$1 == "start" {print $6}' "$t/logs/k2"))" \
  has_cache k2 k1
check "the killed run's container removed" [ "$(grep -c " .*-$k1/long" "$t/docker/removed" 2> /dev/null)" -ge 1 ]
check "the next run took its slot over: $(awk '$1 == "start" {print $4}' "$t/logs/k2")" \
  [ "$(awk '$1 == "start" {print $4}' "$t/logs/k2")" = "$t/work/repo/long" ]

echo "== submodule"
lanes 1
git -C "$r" update-index --cacheinfo "160000,$y,sub"
git -C "$r" commit --quiet -m "b: sub at a commit its URL lacks"
git -C "$r/sub" fetch --quiet origin x2
git -C "$r/sub" checkout --quiet "$x2"
git -C "$r" add sub
git -C "$r" commit --quiet -m "c: sub at x2"
start m1 short
rc=0
wait $! || rc=$?
check "a slot synced past the commit: passes (exit $rc)" [ "$rc" = 0 ]
check "its submodule at the commit's own" [ "$(awk '$1 == "start" {print $5}' "$t/logs/m1")" = "$x2" ]

if [ "$fails" != 0 ]; then
  for f in "$t"/logs/*.out; do
    echo "== ${f##*/}"
    cat "$f"
  done
  echo "ci/local_lib_test.sh: $fails failed" >&2
  exit 1
fi
echo "ci/local_lib_test.sh: every check passed"
