# Making your own build

[Português](COMPILAR.md)

The result is `NSMBW360.xex`, made from the program on **your** disc. The game is not in this repository, and what the
translation makes holds the game's code: use it only on your console and don't share it.

## 1. What you need

- Your European (PAL) disc, **Revision 1**.
- Linux, or Windows with WSL. The tested way is **Debian 13** (in PowerShell: `wsl --install -d Debian`). On WSL, work
  in your Linux folder (`~`), not in `/mnt/c`: it is much faster.
- About 20 GB of free space and preferably 16 GB of RAM.
- The packages:

  ```sh
  sudo apt update
  sudo apt install git build-essential bison flex texinfo libgmp-dev libmpfr-dev libmpc-dev curl xz-utils patch \
    python3 cmake ninja-build
  ```
- The **.NET 8 SDK**: follow [Microsoft's page](https://learn.microsoft.com/dotnet/core/install/linux) for your
  distribution. Check it with `dotnet --version`.

## 2. Extract the disc

In [Dolphin](https://dolphin-emu.org/): right-click the game > **Properties** > **Filesystem** > right-click **Data
Partition** > **Extract Entire Partition...**. The folder you choose gets `files` and `sys`.

## 3. Download the project and its dependencies

```sh
git clone https://github.com/Matherzinho/NSMBW---Xbox-360-Port.git nsmbw360
cd nsmbw360
xenon/setup.sh
```

`setup.sh` downloads xsdk, SDL-xenon, Dear ImGui and xxHash at the versions used in this port, and builds the PowerPC
compiler into `~/xsdk-gcc`. That is the longest part and happens only once.

If it stops asking for **glslang-xenon** (the shader compiler):

```sh
git clone --depth 1 --branch xenon https://github.com/xenosworks/glslang-xenon.git ~/glslang-xenon
cd ~/glslang-xenon && python3 update_glslang_sources.py
cmake -S . -B build -G Ninja -DCMAKE_BUILD_TYPE=Release -DENABLE_OPT=ON -DSPIRV_SKIP_EXECUTABLES=ON -DGLSLANG_TESTS=OFF
cmake --build build
ln -s ~/glslang-xenon/build/StandAlone/glslang ~/xsdk-gcc/bin/glslang
```

Then go back to the project's folder and run `xenon/setup.sh` again.

## 4. Translate the game

```sh
xenon/translate.sh /path/to/disc
```

That is the folder holding `files` and `sys`. The script checks that the disc is the European Revision 1 and writes the
C++ code to `generated_nsmbw/`.

## 5. Build

```sh
xenon/build.sh
```

The result is `build/xenon/NSMBW360.xex`. Later runs rebuild only the `.cpp` files you changed; after changing a `.h`,
use `xenon/build.sh clean`.

The README's performance figures were measured on the port's final version, on the console. These scripts use
slightly different compiler options, and the performance of a build made with them hasn't been measured.

## 6. Copy it to the console

In one folder on the console:

```text
NSMBW360.xex
files\
sys\
```

Start `NSMBW360.xex` from Aurora.

## If something goes wrong

| Message | What to do |
|---|---|
| `Not the European disc (PAL), revision 1` | The disc is from another region or revision. Only PAL Revision 1 works. |
| `glslang-xenon is missing` | Do the glslang-xenon part of step 3. |
| `Run xenon/translate.sh first` | Do step 4 before step 5. |
| `FAILED <file>` | The full error is in `build/xenon/o/`, in the `.err` with the file's name. |
| The PC freezes or runs out of memory | Use fewer jobs: `JOBS=4 xenon/build.sh`. |

Already have a dependency? Give its folder before the command, for example `XSDK=~/xsdk xenon/build.sh`. The variables
are in [`xenon/env.sh`](../xenon/env.sh).

## Where things are

| Folder | Contents |
|---|---|
| `xenon/src` | The Xbox 360 part: video, audio, controls, menu, languages |
| `xenon/shaders` | Shaders for Xenos |
| `xenon/tools` | Build steps |
| `translator` | The PowerPC to C++ translator |
| `runtime` | The Wii's functions rewritten in C++ |
| `projects/nsmbw` | This game's configuration and own functions |
