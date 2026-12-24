# New Super Mario Bros. Wii — Xbox 360

**Português (Brasil)** · [English](README.en.md) · [Español](README.es.md)

![New Super Mario Bros. Wii — Xbox 360](docs/capas/NSMBW360-capa-PT.jpg)

Port nativo de *New Super Mario Bros. Wii* para Xbox 360 com RGH ou JTAG, por **Matherzin / Lil Matt**. O código do jogo é traduzido para C++ e roda direto no processador do console, sem emulador.

> **Este repositório não traz o jogo.** Você precisa do seu próprio disco **europeu (PAL), Revisão 1**. Nenhum arquivo, gráfico, som ou código da Nintendo está aqui. Projeto de fã, sem ligação com a Nintendo ou a Microsoft.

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
- Save automático na pasta do jogo.

Testado do início ao fim em um Xbox 360 real: as 101 fases abertas e rodando, a cena final, os créditos e o save.

### Limitações conhecidas

- Alguns trechos ficam um pouco abaixo de 60 fps: a fase 9-7, partes da 4-38 e da 3-3 e a 8-1 com quatro jogadores. Uma área da 5-2 fica perto de 48 fps.
- Pode haver engasgos curtos em trocas de cena.
- Só o disco europeu (PAL), Revisão 1, funciona.

## Instalação

1. No PC, abra o disco no [Dolphin](https://dolphin-emu.org/): botão direito no jogo > **Propriedades** > **Sistema de arquivos**. Clique com o botão direito em **Partição de dados** > **Extrair partição**. Saem as pastas `files` e `sys`.
2. Coloque tudo na mesma pasta do console, por exemplo `Hdd1\ports\New Super Mario Bros Wii`:

   ```text
   NSMBW360.xex     feito no passo "Faça a sua build"
   files\           do seu disco
   sys\             do seu disco
   ```
3. Abra o `NSMBW360.xex` pela Aurora. Na primeira vez, o jogo prepara os arquivos (precisa de uns 350 MB livres) e pergunta o idioma.

O Title ID é `4E534D57`: use-o para aplicar a capa na Aurora. O save fica em `NAND\title\00010004\534d4e50\wiimj2d.sav`, dentro da pasta do jogo.

## Faça a sua build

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
