#!/usr/bin/env bash
# The gate, on Linux: `cmake --preset debug`, the build, and `ctest --preset debug`
# in an Ubuntu 24.04 container with apt.llvm.org's clang and libc++ (#246).
#
#   tools/linux-check.sh                 # build and run the whole gate, spec_dash included
#   tools/linux-check.sh -R lesh_tests   # extra arguments go to ctest
#   LLVM_VERSION=22 tools/linux-check.sh # another apt.llvm.org major
#   LESH_PRESET=release tools/linux-check.sh # the release build and its tests (#496)
#
# A clean checkout needs `git submodule update --init` first, for googletest.
#
# The presets pin Homebrew's compiler path, so the image puts its LLVM at that
# path and the presets run verbatim. The build directory is a named Docker
# volume mounted over `build/`, so the host's macOS build is never touched and a
# second run is incremental. The tests run as an unprivileged user: several of
# them chmod a directory away from themselves, which root ignores.
set -euo pipefail

# zsh is there for the two zsh corpora, libpcre for the zsh/pcre module, and the
# German and French locales for $langinfo.
#
# spec_dash compares lesh with `dash`, and Ubuntu's own dash is not the one the
# corpus was written against: Debian builds it without LINENO, and its matcher
# has no collating symbols or equivalence classes in brackets. The image builds
# upstream dash 0.5.12 with --enable-fnmatch (glibc's matcher has both), pinned
# by checksum, and the configure step names it as the oracle (#246).
llvm_version="${LLVM_VERSION:-23}"
preset="${LESH_PRESET:-debug}"
root="$(cd "$(dirname "${BASH_SOURCE[0]}")/.." && pwd)"
image="lesh-linux-check:llvm${llvm_version}"
# One build volume per checkout: worktrees running the check side by side would
# otherwise link each other's objects (#248 hit #249's signature this way).
checkout_id="$(printf '%s' "$root" | cksum | cut -d' ' -f1)"
volume="lesh-linux-check-build-llvm${llvm_version}-${checkout_id}"

# The build fetches from apt.llvm.org and the dash site. Without the network
# inside the build it fails, and an image built earlier is still the right one:
# the check runs on that instead, and says so (#380).
build_image() {
docker build --quiet --tag "$image" --build-arg "LLVM_VERSION=${llvm_version}" - <<'DOCKERFILE' >/dev/null
FROM ubuntu:24.04
ARG LLVM_VERSION
ENV DEBIAN_FRONTEND=noninteractive
RUN apt-get update \
 && apt-get install -y --no-install-recommends \
      ca-certificates wget gnupg lsb-release software-properties-common \
      cmake make python3 dash zsh git locales libpcre3 \
 && wget -qO /tmp/llvm.sh https://apt.llvm.org/llvm.sh \
 && bash /tmp/llvm.sh "${LLVM_VERSION}" \
 && apt-get install -y --no-install-recommends \
      "libc++-${LLVM_VERSION}-dev" "libc++abi-${LLVM_VERSION}-dev" \
 && locale-gen en_US.UTF-8 de_DE.UTF-8 fr_FR.UTF-8 \
 && rm -rf /var/lib/apt/lists/* /tmp/llvm.sh
ARG DASH_VERSION=0.5.12
ARG DASH_SHA256=6a474ac46e8b0b32916c4c60df694c82058d3297d8b385b74508030ca4a8f28a
RUN wget -qO /tmp/dash.tar.gz "http://gondor.apana.org.au/~herbert/dash/files/dash-${DASH_VERSION}.tar.gz" \
 && echo "${DASH_SHA256}  /tmp/dash.tar.gz" | sha256sum -c - \
 && tar -xzf /tmp/dash.tar.gz -C /tmp \
 && cd "/tmp/dash-${DASH_VERSION}" \
 && ./configure --enable-fnmatch --prefix=/opt/dash CC="clang-${LLVM_VERSION}" >/dev/null \
 && make -j"$(nproc)" >/dev/null && make install >/dev/null \
 && cd / && rm -rf /tmp/dash.tar.gz "/tmp/dash-${DASH_VERSION}"
RUN mkdir -p /opt/homebrew/opt/llvm/bin \
 && ln -s "/usr/bin/clang-${LLVM_VERSION}" /opt/homebrew/opt/llvm/bin/clang \
 && ln -s "/usr/bin/clang++-${LLVM_VERSION}" /opt/homebrew/opt/llvm/bin/clang++ \
 && ln -s "/usr/bin/llvm-symbolizer-${LLVM_VERSION}" /usr/local/bin/llvm-symbolizer
RUN useradd --create-home lesh && mkdir -p /src/build && chown lesh:lesh /src/build
USER lesh
WORKDIR /src
DOCKERFILE
}
if ! build_image; then
	if docker image inspect "$image" >/dev/null 2>&1; then
		echo "linux-check: docker build failed; running on the existing $image" >&2
	else
		echo "linux-check: docker build failed and there is no $image to fall back on" >&2
		exit 1
	fi
fi

# No -t: the pty cases open their own pty pairs and pass without a terminal,
# so the script runs the same from CI as from a developer's shell. The memory and
# the processes have limits, so that a runaway shell ends the container and not
# the machine (#493).
exec docker run --rm --init --network none --memory 6g --pids-limit 512 \
	--volume "${root}:/src" \
	--volume "${volume}:/src/build" \
	--env "LESH_PRESET=${preset}" \
	"$image" \
	bash -c 'cmake --preset "$LESH_PRESET" -DDASH_EXECUTABLE=/opt/dash/bin/dash >/dev/null \
	         && cmake --build --preset "$LESH_PRESET" -j"$(nproc)" >/dev/null \
	         && if [ "$LESH_PRESET" = debug ]; then ctest --preset debug "$@"
	            else ctest --test-dir "build/$LESH_PRESET" --output-on-failure "$@"; fi' ctest "$@"
