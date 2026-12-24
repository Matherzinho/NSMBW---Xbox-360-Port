#!/bin/bash
# Downloads and builds the dependencies, at the versions this port was made with, into deps/ (the toolchain into
# ~/xsdk-gcc). The toolchain takes from 30 minutes to a few hours, once.
set -eu
. "$(dirname "$0")/env.sh"
get() {   # folder, address, commit
  [ -d "$1/.git" ] || git clone "$2" "$1"
  git -C "$1" checkout -q "$3"
}
mkdir -p "$DEPS"
get "$XSDK" https://github.com/xenosworks/xsdk.git 9e6de98f6b5d737bce0fecd2864edae94bdd2637
get "$SDL" https://github.com/xenosworks/SDL-xenon.git adb87a744ae056f1849718770cf198fa6c4899f9
get "$IMGUI" https://github.com/ocornut/imgui.git 4806a1924ff6181180bf5e4b8b79ab4394118875
get "$XXHASH" https://github.com/Cyan4973/xxHash.git 2ec67caeb18ec15ae60c0853174331089acddfc0
git -C "$XSDK" apply --reverse --check "$ROOT/xenon/patches/xsdk.patch" 2>/dev/null || git -C "$XSDK" apply "$ROOT/xenon/patches/xsdk.patch"
[ -x "${T}g++" ] || (cd "$XSDK" && PREFIX="$GCC_XSDK" WORK="$GCC_XSDK-work" JOBS="$JOBS" tools/toolchain/build.sh)
[ -x "$GCC_XSDK/bin/glslang" ] || { echo "glslang-xenon is missing: build it as deps/xsdk/docs/GETTING_STARTED.md says, then run this again"; exit 1; }
make -C "$XSDK" TOOLCHAIN="$T" build/libxsdk.a -j"$JOBS"
cmake -S "$SDL" -B "$SDL/build-xsdk" -G Ninja -DCMAKE_BUILD_TYPE=Release -DCMAKE_TOOLCHAIN_FILE="$XSDK/cmake/xsdk.cmake" \
  -DXSDK_TOOLCHAIN="$GCC_XSDK" -DSDL_SHARED=OFF -DSDL_STATIC=ON -DSDL_TEST_LIBRARY=OFF
cmake --build "$SDL/build-xsdk" -j "$JOBS"
echo "Dependencies ready."
