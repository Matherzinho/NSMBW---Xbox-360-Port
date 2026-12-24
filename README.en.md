# New Super Mario Bros. Wii — Xbox 360

[Português (Brasil)](README.md) · **English** · [Español](README.es.md)

![New Super Mario Bros. Wii — Xbox 360](docs/capas/NSMBW360-capa-EN.jpg)

Native port of *New Super Mario Bros. Wii* to RGH or JTAG Xbox 360 consoles, by **Matherzin / Lil Matt**. The game's code is translated to C++ and runs directly on the console's processor, with no emulator.

> **This repository does not contain the game.** You need your own **European (PAL), Revision 1** disc. No Nintendo file, graphic, sound or code is here. Fan project, not affiliated with Nintendo or Microsoft.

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

1. On a PC, open the disc in [Dolphin](https://dolphin-emu.org/): right-click the game > **Properties** > **Filesystem**. Right-click **Data Partition** > **Extract Partition**. You get the `files` and `sys` folders.
2. Put everything in one folder on the console, for example `Hdd1\ports\New Super Mario Bros Wii`:

   ```text
   NSMBW360.xex     made in "Make your own build"
   files\           from your disc
   sys\             from your disc
   ```
3. Start `NSMBW360.xex` from Aurora. The first time, the game prepares its files (about 350 MB of free space) and asks for the language.

The Title ID is `4E534D57`: use it to apply the cover in Aurora. The save is `NAND\title\00010004\534d4e50\wiimj2d.sav`, inside the game's folder.

## Make your own build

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
