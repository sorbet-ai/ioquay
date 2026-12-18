#!/usr/bin/env bash
# The Linux job's packages, in one place: installed on the runner (.github/workflows/ci.yml) and in
# ci/linux.Dockerfile, the runner's twin that ci/local.sh runs the Linux job in.
. "$(dirname "$0")/lib.sh"
need apt-get
sudo=""
if [ "$(id -u)" != 0 ]; then need sudo; sudo=sudo; fi
$sudo apt-get update
$sudo apt-get install -y libasound2-dev ninja-build
