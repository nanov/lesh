#!/usr/bin/env bash
# The gate, on Linux: `cmake --preset debug`, the build, and `ctest --preset debug`
# in an Ubuntu 24.04 container with apt.llvm.org's clang and libc++ (#246).
#
#   tools/linux-check.sh                 # build and run the whole gate
#   tools/linux-check.sh -R lesh_tests   # extra arguments go to ctest
#   LLVM_VERSION=22 tools/linux-check.sh # another apt.llvm.org major
#
# The presets pin Homebrew's compiler path, so the image puts its LLVM at that
# path and the presets run verbatim. The build directory is a named Docker
# volume mounted over `build/`, so the host's macOS build is never touched and a
# second run is incremental. The tests run as an unprivileged user: several of
# them chmod a directory away from themselves, which root ignores.
set -euo pipefail

# spec_dash is left out unless asked for (`tools/linux-check.sh -R spec_dash`).
# Its oracle is whatever `dash` the machine has, and Ubuntu's 0.5.12 is built
# without LINENO and without collating symbols in brackets, and leaves signal 16
# unnamed: 14 cases there measure that build rather than lesh (#246).
if [ "$#" -eq 0 ]; then
	set -- -E '^spec_dash$'
	echo "linux-check: spec_dash excluded (Ubuntu's dash is not the oracle the corpus was written against)" >&2
fi

llvm_version="${LLVM_VERSION:-23}"
root="$(cd "$(dirname "${BASH_SOURCE[0]}")/.." && pwd)"
image="lesh-linux-check:llvm${llvm_version}"
volume="lesh-linux-check-build-llvm${llvm_version}"

docker build --quiet --tag "$image" --build-arg "LLVM_VERSION=${llvm_version}" - <<'DOCKERFILE' >/dev/null
FROM ubuntu:24.04
ARG LLVM_VERSION
ENV DEBIAN_FRONTEND=noninteractive
RUN apt-get update \
 && apt-get install -y --no-install-recommends \
      ca-certificates wget gnupg lsb-release software-properties-common \
      cmake make python3 dash git locales \
 && wget -qO /tmp/llvm.sh https://apt.llvm.org/llvm.sh \
 && bash /tmp/llvm.sh "${LLVM_VERSION}" \
 && apt-get install -y --no-install-recommends \
      "libc++-${LLVM_VERSION}-dev" "libc++abi-${LLVM_VERSION}-dev" \
 && locale-gen en_US.UTF-8 \
 && rm -rf /var/lib/apt/lists/* /tmp/llvm.sh
RUN mkdir -p /opt/homebrew/opt/llvm/bin \
 && ln -s "/usr/bin/clang-${LLVM_VERSION}" /opt/homebrew/opt/llvm/bin/clang \
 && ln -s "/usr/bin/clang++-${LLVM_VERSION}" /opt/homebrew/opt/llvm/bin/clang++ \
 && ln -s "/usr/bin/llvm-symbolizer-${LLVM_VERSION}" /usr/local/bin/llvm-symbolizer
RUN useradd --create-home lesh && mkdir -p /src/build && chown lesh:lesh /src/build
USER lesh
WORKDIR /src
DOCKERFILE

# No -t: the pty cases open their own pty pairs and pass without a terminal,
# so the script runs the same from CI as from a developer's shell.
exec docker run --rm \
	--volume "${root}:/src" \
	--volume "${volume}:/src/build" \
	"$image" \
	bash -c 'cmake --preset debug >/dev/null && cmake --build --preset debug -j"$(nproc)" >/dev/null \
	         && ctest --preset debug "$@"' ctest "$@"
