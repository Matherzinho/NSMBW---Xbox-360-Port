# New Super Mario Bros. Wii — Xbox 360

**Português (Brasil)** · [English](README.en.md) · [Español](README.es.md)

### [⬇️ Baixar o port para Xbox 360](https://github.com/Matherzinho/NSMBW---Xbox-360-Port/releases/latest/download/NSMBW360-Xbox360.zip)

Grátis. Depois é só seguir o passo a passo em [Instalação](#instalação).

![New Super Mario Bros. Wii — Xbox 360](docs/capas/NSMBW360-capa-PT.jpg)

Port nativo de *New Super Mario Bros. Wii* para Xbox 360 com RGH ou JTAG, por **Matherzin / Lil Matt**. O código do jogo é traduzido para C++ e roda direto no processador do console, sem emulador.

> **Este repositório não traz o jogo.** Você precisa do seu próprio disco **europeu (PAL), Revisão 1**. Nenhum arquivo do jogo (gráficos, sons ou fases) está aqui nem no download. Projeto de fã, sem ligação com a Nintendo ou a Microsoft.

## Trailer

[![Assista ao trailer no YouTube (em inglês)](docs/imagens/trailer.jpg)](https://www.youtube.com/watch?v=jxwMmnH8pqc)

## Canais

Acompanhe os ports e os vídeos no YouTube: [Matherzin](https://www.youtube.com/@matherzin) · [Lil Matt](https://www.youtube.com/@LilMattGaming)

## Imagens do port no Xbox 360

| ![Tela de título](docs/imagens/titulo.jpg) | ![Abertura](docs/imagens/abertura.jpg) |
|---|---|
| ![Mundo 1](docs/imagens/mundo1.jpg) | ![Mundo 3](docs/imagens/mundo3.jpg) |
| ![Mundo 8](docs/imagens/mundo8.jpg) | ![Mapa do mundo 1](docs/imagens/mapa.jpg) |
| ![Deserto](docs/imagens/deserto.jpg) | ![Quatro jogadores](docs/imagens/quatro-jogadores.jpg) |

## O que tem

- **60 quadros por segundo em quase todo o jogo**, em 720p.
- De 1 a 4 jogadores, com a Batalha de Moedas e o Modo Livre.
- Controle do Xbox 360 com vibração e botões configuráveis.
- **Seis idiomas:** português do Brasil, inglês, espanhol, francês, alemão e italiano. O português é montado no console a partir do seu disco.
- Menu de opções dentro do jogo: idioma, vibração, tela 16:9 ou 4:3, contador de FPS, volumes e controles.
- O save fica na pasta do jogo.

Testado do início ao fim em um Xbox 360 real: as 101 fases abertas e rodando, a cena final, os créditos e o save.

### Limitações conhecidas

- Alguns trechos ficam um pouco abaixo de 60 fps: a fase 9-7, partes da 4-38 e da 3-3 e a 8-1 com quatro jogadores. Uma área da 5-2 fica perto de 48 fps.
- Pode haver engasgos curtos em trocas de cena.
- Só o disco europeu (PAL), Revisão 1, funciona.

## Instalação

**Você precisa de:**

- um Xbox 360 com **RGH ou JTAG** e a Aurora;
- a cópia do **seu disco** de *New Super Mario Bros. Wii*, versão **europeia (PAL), Revisão 1**. Para copiar o seu disco num Wii, veja o [guia do Dolphin](https://dolphin-emu.org/docs/guides/ripping-games/) (em inglês);
- um PC com o [Dolphin](https://dolphin-emu.org/), usado só para abrir a cópia do disco;
- cerca de **800 MB livres** no console.

### 1. Baixe o port

Baixe o [NSMBW360-Xbox360.zip](https://github.com/Matherzinho/NSMBW---Xbox-360-Port/releases/latest/download/NSMBW360-Xbox360.zip) e extraia. Dentro dele há uma pasta pronta, `New Super Mario Bros Wii`.

### 2. Tire as pastas `files` e `sys` do seu disco

1. Abra o Dolphin e clique com o botão direito no jogo > **Propriedades**.
2. Na aba **Sistema de Arquivos**, clique com o botão direito em **Partição de Dados** > **Extrair Partição Inteira...**
3. Escolha a pasta `New Super Mario Bros Wii` do passo 1.

A pasta deve ficar assim:

```text
New Super Mario Bros Wii\
   NSMBW360.xex     do download
   files\           do seu disco
   sys\             do seu disco
```

### 3. Copie a pasta para o console

Escolha o jeito que preferir:

| Jeito | Como fazer |
|---|---|
| **Pendrive ou HD externo** | Formate em **FAT32**, copie a pasta inteira e ligue no console. Dá para jogar direto dele ou copiar para o HD interno pelo gerenciador de arquivos da Aurora. |
| **Rede (FTP)** | No PC, abra o [FileZilla](https://filezilla-project.org/). Em **Host**, digite o IP que aparece na Aurora; usuário e senha padrão da Aurora: `xboxftp`; porta `21`. Arraste a pasta para `Hdd1`, por exemplo em `Hdd1\Games`. |

### 4. Abra e jogue

1. Na Aurora, abra o gerenciador de arquivos, entre na pasta e abra o `NSMBW360.xex`.
2. Na primeira vez, o jogo prepara os arquivos. Leva mais ou menos um minuto e só acontece uma vez.
3. Escolha o idioma e aperte **A**. Pronto!

Para o jogo aparecer na biblioteca da Aurora: **Start** > **Settings** > **Content** > **Manage Paths**, adicione a pasta onde você colocou o jogo e mande procurar (**Scan**).

### Se algo der errado

| O que acontece | O que fazer |
|---|---|
| O jogo diz que os arquivos estão incompletos ou são de outra versão | Confira se `files` e `sys` estão ao lado do `NSMBW360.xex` e se o disco é o europeu, Revisão 1. Se estiver certo, copie as duas pastas de novo. |
| Só aparece a pasta `DATA` | Você extraiu o disco inteiro. Use as pastas `files` e `sys` que estão dentro dela. |
| O console não reconhece o pendrive | Formate em FAT32. NTFS e exFAT não funcionam. |
| O FileZilla não conecta | O PC e o console precisam estar na mesma rede, com a Aurora aberta e o FTP ligado nas configurações dela. |
| Outro problema | Abra uma [issue](https://github.com/Matherzinho/NSMBW---Xbox-360-Port/issues) e anexe o `nsmbw360.log`, que fica na pasta do jogo. |

O Title ID é `4E534D57`: use-o para aplicar a capa na Aurora. O save fica em `NAND\title\00010004\534d4e50\wiimj2d.sav`, dentro da pasta do jogo.

## Para programadores: faça a sua build

Você precisa de Linux ou WSL (Debian ou Ubuntu), do **.NET 8 SDK**, de uns 20 GB livres e das pastas `files` e `sys` do seu disco.

```sh
git clone https://github.com/Matherzinho/NSMBW---Xbox-360-Port.git nsmbw360
cd nsmbw360
xenon/setup.sh                        # baixa e compila as dependências (uma vez)
xenon/translate.sh /caminho/do/disco  # traduz o código do SEU disco
xenon/build.sh                        # gera build/xenon/NSMBW360.xex
```

O passo a passo completo, com os pacotes necessários e a solução dos erros comuns, está em [docs/COMPILAR.md](docs/COMPILAR.md).

## Controles

| Botão | Na fase |
|---|---|
| A | Pular |
| X ou Y | Correr, pegar e soltar bola de fogo |
| B | Bolha (multijogador) |
| LB ou RB | Girar (sacudir o Wii Remote) |
| LT e RT, ou analógico direito | Inclinar |
| Start | Pausar |

No mapa: A entra na fase, X ou B abre os itens, Y olha o mapa e Start abre o menu.

## Capas

Capa completa para impressão ou para a Aurora: [português](docs/capas/NSMBW360-capa-PT.jpg) · [inglês](docs/capas/NSMBW360-capa-EN.jpg) · [espanhol](docs/capas/NSMBW360-capa-ES.jpg)

## Créditos e licença

- **Port para Xbox 360:** Matherzin / Lil Matt
- **[NSMBWiicompiled](https://github.com/ral1009/NSMBWiicompiled)**, a base deste port, feito a partir do **[WiiCompiled](https://github.com/patchzyy/Wiicompiled)**
- **[NSMBW-Decomp](https://github.com/NSMBW-Community/NSMBW-Decomp)**, referência sobre o funcionamento do jogo
- **[xsdk](https://github.com/xenosworks/xsdk)** e **[SDL-xenon](https://github.com/xenosworks/SDL-xenon)**, que permitem compilar para o Xbox 360
- **[aurora](https://github.com/encounter/aurora)**, SDL, Dear ImGui, Crypto++ e as demais bibliotecas em [THIRD-PARTY-NOTICES.md](THIRD-PARTY-NOTICES.md) e [licencas](licencas)

O código está sob a [GPL-3.0](LICENSE). *New Super Mario Bros. Wii* © 2009 Nintendo. Xbox 360 é marca da Microsoft. A arte das capas e as marcas pertencem aos seus donos e não fazem parte da licença do código.
