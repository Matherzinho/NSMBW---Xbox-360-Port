# New Super Mario Bros. Wii — Xbox 360

[Português (Brasil)](README.md) · [English](README.en.md) · **Español**

### [⬇️ Descargar el port para Xbox 360](https://github.com/Matherzinho/NSMBW---Xbox-360-Port/releases/latest/download/NSMBW360-Xbox360.zip)

Gratis. Después sigue los pasos de [Instalación](#instalación).

![New Super Mario Bros. Wii — Xbox 360](docs/capas/NSMBW360-capa-ES.jpg)

Port nativo de *New Super Mario Bros. Wii* para Xbox 360 con RGH o JTAG, por **Matherzin / Lil Matt**. El código del juego se traduce a C++ y funciona directamente en el procesador de la consola, sin emulador.

> **Este repositorio no incluye el juego.** Necesitas tu propio disco **europeo (PAL), Revisión 1**. Ningún archivo del juego (gráficos, sonidos o niveles) está aquí ni en la descarga. Proyecto de fans, sin relación con Nintendo ni Microsoft.

## Tráiler

[![Mira el tráiler en YouTube (en inglés)](docs/imagens/trailer.jpg)](https://www.youtube.com/watch?v=jxwMmnH8pqc)

## Canales

Sigue los ports y los videos en YouTube: [Matherzin](https://www.youtube.com/@matherzin) · [Lil Matt](https://www.youtube.com/@LilMattGaming)

## El port en Xbox 360

| ![Pantalla de título](docs/imagens/titulo.jpg) | ![Introducción](docs/imagens/abertura.jpg) |
|---|---|
| ![Mundo 1](docs/imagens/mundo1.jpg) | ![Mundo 3](docs/imagens/mundo3.jpg) |
| ![Mundo 8](docs/imagens/mundo8.jpg) | ![Mapa del mundo 1](docs/imagens/mapa.jpg) |
| ![Desierto](docs/imagens/deserto.jpg) | ![Cuatro jugadores](docs/imagens/quatro-jogadores.jpg) |

## Características

- **60 imágenes por segundo en casi todo el juego**, en 720p.
- De 1 a 4 jugadores, con Batalla de monedas y Modo libre.
- Mando de Xbox 360 con vibración y botones configurables.
- **Seis idiomas:** español, inglés, portugués de Brasil, francés, alemán e italiano. El portugués se crea en la consola a partir de tu disco.
- Menú de opciones en el juego: idioma, vibración, 16:9 o 4:3, contador de FPS, volumen y controles.
- La partida se guarda en la carpeta del juego.

Probado de principio a fin en una Xbox 360 real: los 101 niveles abiertos y en funcionamiento, el final, los créditos y el guardado.

### Limitaciones conocidas

- Algunas partes quedan un poco por debajo de 60 fps: el nivel 9-7, partes del 4-38 y del 3-3, y el 8-1 con cuatro jugadores. Una zona del 5-2 queda cerca de 48 fps.
- Puede haber tirones breves al cambiar de escena.
- Solo funciona el disco europeo (PAL), Revisión 1.

## Instalación

**Necesitas:**

- una Xbox 360 con **RGH o JTAG** y Aurora;
- la copia de **tu propio disco** de *New Super Mario Bros. Wii*, versión **europea (PAL), Revisión 1**. Para copiar tu disco en una Wii, mira la [guía de Dolphin](https://dolphin-emu.org/docs/guides/ripping-games/) (en inglés);
- un PC con [Dolphin](https://dolphin-emu.org/), solo para abrir la copia del disco;
- unos **800 MB libres** en la consola.

### 1. Descarga el port

Descarga [NSMBW360-Xbox360.zip](https://github.com/Matherzinho/NSMBW---Xbox-360-Port/releases/latest/download/NSMBW360-Xbox360.zip) y extráelo. Dentro hay una carpeta lista, `New Super Mario Bros Wii`.

### 2. Saca las carpetas `files` y `sys` de tu disco

1. Abre Dolphin y haz clic derecho en el juego > **Propiedades**.
2. En la pestaña **Sistema de archivos**, clic derecho en **Partición de datos** > **Extraer la partición entera...**
3. Elige la carpeta `New Super Mario Bros Wii` del paso 1.

La carpeta debe quedar así:

```text
New Super Mario Bros Wii\
   NSMBW360.xex     de la descarga
   files\           de tu disco
   sys\             de tu disco
```

### 3. Copia la carpeta a la consola

Elige la forma que prefieras:

| Forma | Cómo hacerlo |
|---|---|
| **Memoria USB o disco externo** | Formatea en **FAT32**, copia la carpeta entera y conéctala a la consola. Puedes jugar desde ahí o copiarla al disco interno con el administrador de archivos de Aurora. |
| **Red (FTP)** | En el PC, abre [FileZilla](https://filezilla-project.org/). En **Servidor**, escribe la IP que muestra Aurora; usuario y contraseña por defecto de Aurora: `xboxftp`; puerto `21`. Arrastra la carpeta a `Hdd1`, por ejemplo a `Hdd1\Games`. |

### 4. Abre y juega

1. En Aurora, abre el administrador de archivos, entra en la carpeta y abre `NSMBW360.xex`.
2. La primera vez, el juego prepara los archivos. Tarda más o menos un minuto y solo ocurre una vez.
3. Elige el idioma y pulsa **A**. ¡Listo!

Para ver el juego en la biblioteca de Aurora: **Start** > **Settings** > **Content** > **Manage Paths**, añade la carpeta donde pusiste el juego y ejecuta **Scan**.

### Si algo sale mal

| Qué pasa | Qué hacer |
|---|---|
| El juego dice que los archivos están incompletos o son de otra versión | Comprueba que `files` y `sys` estén junto a `NSMBW360.xex` y que el disco sea el europeo, Revisión 1. Si es así, copia las dos carpetas de nuevo. |
| Solo aparece la carpeta `DATA` | Extrajiste el disco entero. Usa las carpetas `files` y `sys` que hay dentro. |
| La consola no reconoce la memoria USB | Formatéala en FAT32. NTFS y exFAT no funcionan. |
| FileZilla no conecta | El PC y la consola deben estar en la misma red, con Aurora abierta y el FTP activado en sus ajustes. |
| Otro problema | Abre una [issue](https://github.com/Matherzinho/NSMBW---Xbox-360-Port/issues) y adjunta `nsmbw360.log`, que está en la carpeta del juego. |

El Title ID es `4E534D57`: úsalo para aplicar la carátula en Aurora. La partida está en `NAND\title\00010004\534d4e50\wiimj2d.sav`, dentro de la carpeta del juego.

## Para programadores: haz tu propia build

Necesitas Linux o WSL (Debian o Ubuntu), el **.NET 8 SDK**, unos 20 GB libres y las carpetas `files` y `sys` de tu disco.

```sh
git clone https://github.com/Matherzinho/NSMBW---Xbox-360-Port.git nsmbw360
cd nsmbw360
xenon/setup.sh                       # descarga y compila las dependencias (una vez)
xenon/translate.sh /ruta/del/disco   # traduce el código de TU disco
xenon/build.sh                       # crea build/xenon/NSMBW360.xex
```

La guía completa (en inglés) está en [docs/BUILDING.md](docs/BUILDING.md).

## Controles

| Botón | En el nivel |
|---|---|
| A | Saltar |
| X o Y | Correr, agarrar y lanzar bolas de fuego |
| B | Burbuja (multijugador) |
| LB o RB | Girar (agitar el Wii Remote) |
| LT y RT, o el stick derecho | Inclinar |
| Start | Pausa |

En el mapa: A entra en el nivel, X o B abre los objetos, Y mira el mapa y Start abre el menú.

## Carátulas

Carátula completa para imprimir o para Aurora: [español](docs/capas/NSMBW360-capa-ES.jpg) · [inglés](docs/capas/NSMBW360-capa-EN.jpg) · [portugués](docs/capas/NSMBW360-capa-PT.jpg)

## Créditos y licencia

- **Port para Xbox 360:** Matherzin / Lil Matt
- **[NSMBWiicompiled](https://github.com/ral1009/NSMBWiicompiled)**, la base de este port, creado a partir de **[WiiCompiled](https://github.com/patchzyy/Wiicompiled)**
- **[NSMBW-Decomp](https://github.com/NSMBW-Community/NSMBW-Decomp)**, referencia sobre el funcionamiento del juego
- **[xsdk](https://github.com/xenosworks/xsdk)** y **[SDL-xenon](https://github.com/xenosworks/SDL-xenon)**, que permiten compilar para Xbox 360
- **[aurora](https://github.com/encounter/aurora)**, SDL, Dear ImGui, Crypto++ y las demás bibliotecas en [THIRD-PARTY-NOTICES.md](THIRD-PARTY-NOTICES.md) y [licencas](licencas)

El código está bajo la [GPL-3.0](LICENSE). *New Super Mario Bros. Wii* © 2009 Nintendo. Xbox 360 es una marca de Microsoft. El arte de las carátulas y las marcas pertenecen a sus dueños y no forman parte de la licencia del código.
