#!/bin/sh
# Times the program on a recording, in about a minute. Run it when the computer is quiet.
#   sh bench.sh <build folder> <recording> [another build of replay to compare with]
set -eu
build=${1:-build} recording=${2:-data/session.fxr} before=${3:-}
exec python3 "$(dirname "$0")/tests/bench.py" "$build/replay" "$recording" "$before"
