#!/usr/bin/env bash
# Builds and runs the core unit tests with the host C++ compiler.
set -euo pipefail
here="$(cd "$(dirname "${BASH_SOURCE[0]}")" && pwd)"
out="${TMPDIR:-/tmp}/gamecap-core-tests"
"${CXX:-g++}" -std=c++17 -O1 -g -Wall -Wextra -pthread \
	"$here/core_tests.cpp" \
	"$here"/../src/core/*.cpp \
	-o "$out"
"$out"
