# New Super Mario Bros. Wii — Xbox 360

[Português (Brasil)](README.md) · **English** · [Español](README.es.md)

### [⬇️ Download the port for Xbox 360](https://github.com/Matherzinho/NSMBW---Xbox-360-Port/releases/latest/download/NSMBW360-Xbox360.zip)

Free. Then follow the steps in [Installation](#installation).

![New Super Mario Bros. Wii — Xbox 360](docs/capas/NSMBW360-capa-EN.jpg)

Native port of *New Super Mario Bros. Wii* to RGH or JTAG Xbox 360 consoles, by **Matherzin / Lil Matt**. The game's code is translated to C++ and runs directly on the console's processor, with no emulator.

> **This repository does not contain the game.** You need your own **European (PAL), Revision 1** disc. No game file (graphics, sounds or levels) is here or in the download. Fan project, not affiliated with Nintendo or Microsoft.

## Trailer

[![Watch the trailer on YouTube](docs/imagens/trailer.jpg)](https://www.youtube.com/watch?v=jxwMmnH8pqc)

## Channels

Follow the ports and videos on YouTube: [Matherzin](https://www.youtube.com/@matherzin) · [Lil Matt](https://www.youtube.com/@LilMattGaming)

## The port on Xbox 360

| ![Title screen](docs/imagens/titulo.jpg) | ![Opening](docs/imagens/abertura.jpg) |
|---|---|
| ![World 1](docs/imagens/mundo1.jpg) | ![World 3](docs/imagens/mundo3.jpg) |
| ![World 8](docs/imagens/mundo8.jpg) | ![World 1 map](docs/imagens/mapa.jpg) |
| ![Desert](docs/imagens/deserto.jpg) | ![Four players](docs/imagens/quatro-jogadores.jpg) |

## Features

- **60 frames per second in almost the entire game**, at 720p.
- 1 to 4 players, with Coin Battle and Free Mode.
- Xbox 360 controller with rumble and remappable buttons.
- **Six languages:** English, Spanish, Brazilian Portuguese, French, German and Italian. Portuguese is built on the console from your own disc.
- In-game options menu: language, rumble, 16:9 or 4:3, FPS counter, volumes and controls.
- Saves in the game's folder.

Tested from beginning to end on a real Xbox 360: all 101 courses opened and running, the ending, the credits and saving.

### Known limitations

- Some parts run a little below 60 fps: course 9-7, parts of 4-38 and 3-3, and 8-1 with four players. One area of 5-2 runs near 48 fps.
- There may be short hitches on scene changes.
- Only the European (PAL), Revision 1 disc works.

## Installation

**You need:**

- an Xbox 360 with **RGH or JTAG** and Aurora;
- the copy of **your own disc** of *New Super Mario Bros. Wii*, **European (PAL), Revision 1**. To copy your disc on a Wii, see the [Dolphin guide](https://dolphin-emu.org/docs/guides/ripping-games/);
- a PC with [Dolphin](https://dolphin-emu.org/), used only to open the disc copy;
- about **800 MB free** on the console.

### 1. Download the port

Download [NSMBW360-Xbox360.zip](https://github.com/Matherzinho/NSMBW---Xbox-360-Port/releases/latest/download/NSMBW360-Xbox360.zip) and extract it. Inside there is a ready-made folder, `New Super Mario Bros Wii`.

### 2. Get the `files` and `sys` folders from your disc

1. Open Dolphin and right-click the game > **Properties**.
2. In the **Filesystem** tab, right-click **Data Partition** > **Extract Entire Partition...**
3. Choose the `New Super Mario Bros Wii` folder from step 1.

The folder should look like this:

```text
New Super Mario Bros Wii\
   NSMBW360.xex     from the download
   files\           from your disc
   sys\             from your disc
```

### 3. Copy the folder to the console

Pick the way you prefer:

| Way | How to do it |
|---|---|
| **USB stick or external drive** | Format it as **FAT32**, copy the whole folder and plug it into the console. Play straight from it, or copy it to the internal drive with Aurora's file manager. |
| **Network (FTP)** | On the PC, open [FileZilla](https://filezilla-project.org/). In **Host**, type the IP shown in Aurora; Aurora's default user and password: `xboxftp`; port `21`. Drag the folder to `Hdd1`, for example into `Hdd1\Games`. |

### 4. Start and play

1. In Aurora, open the file manager, go to the folder and start `NSMBW360.xex`.
2. The first time, the game prepares its files. It takes about a minute and happens only once.
3. Choose the language and press **A**. Done!

To see the game in Aurora's library: **Start** > **Settings** > **Content** > **Manage Paths**, add the folder where you put the game and run **Scan**.

### If something goes wrong

| What happens | What to do |
|---|---|
| The game says the files are incomplete or from another version | Check that `files` and `sys` are next to `NSMBW360.xex` and that the disc is the European one, Revision 1. If so, copy both folders again. |
| You only see a `DATA` folder | You extracted the whole disc. Use the `files` and `sys` folders inside it. |
| The console does not see the USB stick | Format it as FAT32. NTFS and exFAT do not work. |
| FileZilla does not connect | The PC and the console must be on the same network, with Aurora open and FTP turned on in its settings. |
| Something else | Open an [issue](https://github.com/Matherzinho/NSMBW---Xbox-360-Port/issues) and attach `nsmbw360.log`, found in the game's folder. |

The Title ID is `4E534D57`: use it to apply the cover in Aurora. The save is `NAND\title\00010004\534d4e50\wiimj2d.sav`, inside the game's folder.

## For developers: make your own build

You need Linux or WSL (Debian or Ubuntu), the **.NET 8 SDK**, about 20 GB of free space, and the `files` and `sys` folders of your disc.

```sh
git clone https://github.com/Matherzinho/NSMBW---Xbox-360-Port.git nsmbw360
cd nsmbw360
xenon/setup.sh                      # downloads and builds the dependencies (once)
xenon/translate.sh /path/to/disc    # translates the code of YOUR disc
xenon/build.sh                      # makes build/xenon/NSMBW360.xex
```

The full guide, with the packages you need and fixes for common errors, is in [docs/BUILDING.md](docs/BUILDING.md).

## Controls

| Button | In a course |
|---|---|
| A | Jump |
| X or Y | Run, grab and throw fireballs |
| B | Bubble (multiplayer) |
| LB or RB | Spin (shaking the Wii Remote) |
| LT and RT, or the right stick | Tilt |
| Start | Pause |

On the map: A enters a course, X or B opens the items, Y looks around and Start opens the menu.

## Covers

Full cover for printing or for Aurora: [English](docs/capas/NSMBW360-capa-EN.jpg) · [Spanish](docs/capas/NSMBW360-capa-ES.jpg) · [Portuguese](docs/capas/NSMBW360-capa-PT.jpg)

## Credits and license

- **Xbox 360 port:** Matherzin / Lil Matt
- **[NSMBWiicompiled](https://github.com/ral1009/NSMBWiicompiled)**, the base of this port, itself made from **[WiiCompiled](https://github.com/patchzyy/Wiicompiled)**
- **[NSMBW-Decomp](https://github.com/NSMBW-Community/NSMBW-Decomp)**, reference on how the game works
- **[xsdk](https://github.com/xenosworks/xsdk)** and **[SDL-xenon](https://github.com/xenosworks/SDL-xenon)**, which make building for the Xbox 360 possible
- **[aurora](https://github.com/encounter/aurora)**, SDL, Dear ImGui, Crypto++ and the other libraries in [THIRD-PARTY-NOTICES.md](THIRD-PARTY-NOTICES.md) and [licencas](licencas)

The code is under the [GPL-3.0](LICENSE). *New Super Mario Bros. Wii* © 2009 Nintendo. Xbox 360 is a trademark of Microsoft. The cover art and trademarks belong to their owners and are not covered by the code's license.
