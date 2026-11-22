#!/usr/bin/env bash
# Builds the probe on Linux or macOS.
set -eu
here=$(cd "$(dirname "$0")" && pwd)
mkdir -p "$here/build"
${CXX:-c++} -std=c++17 -O2 -g -Wall -Wextra -pthread "$here/probe.cpp" -o "$here/build/probe"
echo "built $here/build/probe"
