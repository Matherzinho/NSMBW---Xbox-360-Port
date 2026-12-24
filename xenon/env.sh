# The folders of the dependencies. Set any of these before the scripts to use your own copies.
ROOT="$(cd "$(dirname "${BASH_SOURCE[0]}")/.." && pwd)"
DEPS="${DEPS:-$ROOT/deps}"
export XSDK="${XSDK:-$DEPS/xsdk}"                 # github.com/xenosworks/xsdk
SDL="${SDL:-$DEPS/SDL-xenon}"                     # github.com/xenosworks/SDL-xenon, built in build-xsdk
IMGUI="${IMGUI:-$DEPS/imgui}"
XXHASH="${XXHASH:-$DEPS/xxHash}"
GCC_XSDK="${GCC_XSDK:-$HOME/xsdk-gcc}"            # the PowerPC toolchain
T="$GCC_XSDK/bin/powerpc-xsdk-elf-"
JOBS="${JOBS:-$(nproc)}"
