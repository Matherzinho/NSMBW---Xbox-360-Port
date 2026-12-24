# Como fazer a sua build

[English](BUILDING.md)

O resultado é o `NSMBW360.xex`, feito a partir do programa do **seu** disco. O jogo não está neste repositório, e o que
a tradução gera contém código do jogo: use só no seu console e não compartilhe.

## 1. O que você precisa

- O seu disco europeu (PAL), **Revisão 1**.
- Linux, ou Windows com WSL. O caminho testado é o **Debian 13** (no PowerShell: `wsl --install -d Debian`). No WSL,
  trabalhe na sua pasta do Linux (`~`), não em `/mnt/c`: é bem mais rápido.
- Uns 20 GB livres e, de preferência, 16 GB de RAM.
- Os pacotes:

  ```sh
  sudo apt update
  sudo apt install git build-essential bison flex texinfo libgmp-dev libmpfr-dev libmpc-dev curl xz-utils patch \
    python3 cmake ninja-build
  ```
- O **.NET 8 SDK**: siga a [página da Microsoft](https://learn.microsoft.com/dotnet/core/install/linux) para a sua
  distribuição. Confira com `dotnet --version`.

## 2. Extraia o disco

No [Dolphin](https://dolphin-emu.org/): botão direito no jogo > **Propriedades** > **Sistema de arquivos** > botão
direito em **Partição de dados** > **Extrair Partição Inteira...**. A pasta escolhida fica com `files` e `sys`.

## 3. Baixe o projeto e as dependências

```sh
git clone https://github.com/Matherzinho/NSMBW---Xbox-360-Port.git nsmbw360
cd nsmbw360
xenon/setup.sh
```

O `setup.sh` baixa o xsdk, o SDL-xenon, o Dear ImGui e o xxHash nas versões usadas neste port e compila o compilador
PowerPC em `~/xsdk-gcc`. Essa parte é a mais demorada e só acontece uma vez.

Se ele parar pedindo o **glslang-xenon** (o compilador de shaders), faça:

```sh
git clone --depth 1 --branch xenon https://github.com/xenosworks/glslang-xenon.git ~/glslang-xenon
cd ~/glslang-xenon && python3 update_glslang_sources.py
cmake -S . -B build -G Ninja -DCMAKE_BUILD_TYPE=Release -DENABLE_OPT=ON -DSPIRV_SKIP_EXECUTABLES=ON -DGLSLANG_TESTS=OFF
cmake --build build
ln -s ~/glslang-xenon/build/StandAlone/glslang ~/xsdk-gcc/bin/glslang
```

Depois volte à pasta do projeto e rode `xenon/setup.sh` de novo.

## 4. Traduza o jogo

```sh
xenon/translate.sh /caminho/do/disco
```

É a pasta que contém `files` e `sys`. O script confere se o disco é o europeu, Revisão 1, e gera o código C++ em
`generated_nsmbw/`.

## 5. Compile

```sh
xenon/build.sh
```

O resultado é `build/xenon/NSMBW360.xex`. Nas próximas vezes só recompila os `.cpp` alterados; se mudar um `.h`, use
`xenon/build.sh clean`.

Os números de desempenho do README foram medidos na versão final do port, no console. Estes scripts usam opções
de compilação um pouco diferentes, e o desempenho da build feita com eles não foi medido.

## 6. Coloque no console

Na mesma pasta do console:

```text
NSMBW360.xex
files\
sys\
```

Abra o `NSMBW360.xex` pela Aurora.

## Se algo der errado

| Mensagem | O que fazer |
|---|---|
| `Not the European disc (PAL), revision 1` | O disco é de outra região ou revisão. Só o PAL, Revisão 1, funciona. |
| `glslang-xenon is missing` | Faça a parte do glslang-xenon no passo 3. |
| `Run xenon/translate.sh first` | Faça o passo 4 antes do 5. |
| `FAILED <arquivo>` | O erro completo está em `build/xenon/o/`, no `.err` com o nome do arquivo. |
| O PC trava ou falta memória | Use menos tarefas: `JOBS=4 xenon/build.sh`. |

Já tem alguma das dependências? Informe a pasta antes do comando, por exemplo `XSDK=~/xsdk xenon/build.sh`. As
variáveis estão em [`xenon/env.sh`](../xenon/env.sh).

## Onde está cada coisa

| Pasta | Conteúdo |
|---|---|
| `xenon/src` | A parte do Xbox 360: vídeo, áudio, controles, menu, idiomas |
| `xenon/shaders` | Shaders do Xenos |
| `xenon/tools` | Etapas da build |
| `translator` | O tradutor de PowerPC para C++ |
| `runtime` | As funções do Wii refeitas em C++ |
| `projects/nsmbw` | Configuração e funções próprias deste jogo |
