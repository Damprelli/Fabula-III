# Fable III Recompiled — Fable III nativo para Windows

<a href="https://recomplauncher.com"><picture><source media="(prefers-color-scheme: dark)" srcset="https://recomplauncher.com/assets/press/launcher/badge-light.svg"><img alt="Get it on RecompLauncher" src="https://recomplauncher.com/assets/press/launcher/badge-dark.svg" height="48"></picture></a>

Recompilação estática do **Fable III** (Xbox 360, title ID `4D5308D6`) para
Windows x64 nativo. O código PowerPC do jogo é traduzido para C++ pelo
`rexglue codegen` do [ReXGlue SDK](https://github.com/rexglue/rexglue-sdk),
guiado pelo [`fable_3_manifest.toml`](fable_3_manifest.toml).

Desde a versão 0.8.5 o jogo roda sobre um **runtime próprio**, sem emulador:
kernel, arquivos, saves, áudio (XAudio2 + decodificador XMA) e um renderizador
**Direct3D 11** próprio, com escala de resolução e **AMD FSR 3.1** / **Intel XeSS**.
Do SDK, só a ferramenta de codegen continua sendo usada.

- **Nenhum arquivo do jogo incluído**: este repositório contém apenas código-fonte.
  Você precisa da sua própria cópia do jogo, a partir de um disco que você possui.
  Pedidos ou links de cópias piratas serão removidos.
- **Nada do jogo é distribuído, nem compilado**: o jogo é recompilado **no seu PC,
  a partir do seu disco**. O instalador não traz nenhum código do jogo.
- **Instalador gráfico**: extrai a sua ISO, instala as ferramentas de compilação
  e recompila o jogo, com barra de progresso.

---

## 🚧 Situação atual

Jogável e em desenvolvimento. **Falta pouco para a versão 1.0.** O que ainda falta:

- acabar com as quedas de FPS que restam em algumas áreas abertas grandes;
- diminuir o rastro (ghosting) do FSR e do XeSS em objetos rápidos;
- menos travadas na primeira vez que cada área carrega (compilação de shaders);
- testar em placas NVIDIA e Intel (só foi testado numa AMD RX 6600);
- jogar a versão nativa do começo ao fim, conferindo a tradução e o teclado e mouse.

**DLSS está nos planos**, mas sem uma placa da NVIDIA para testar isso pode
demorar mais do que o previsto.

A CPU precisa de AVX2 (qualquer Intel desde 2013 ou AMD desde 2015).

## 📦 Download e instalação (recomendado)

Baixe o **`Fable3Recompiled-vX.Y.Z-Windows-x64.zip`** (ou só o
`Fable3Launcher-X.Y.Z.exe`) na página de [Releases](../../releases). Não use o
"Source code (zip)", que contém só o código-fonte. Você vai precisar de:

- a imagem (`.iso`) do seu próprio disco de Fable III para Xbox 360;
- cerca de 20 GB livres: uns 6 GB para os arquivos do jogo, mais as ferramentas
  de compilação e a compilação;
- conexão com a internet para baixar as ferramentas de compilação.

1. Coloque o `Fable3Launcher.exe` numa pasta vazia (por exemplo `C:\Jogos\Fable3`)
   e abra.
2. Vá em **Setup** e faça os três passos na ordem:
   1. **Game files**: escolha a sua `.iso`. O launcher confere primeiro a versão
      do jogo e depois extrai o disco para a pasta `game\`, ao lado dele.
   2. **Build tools**: instala o que estiver faltando:
      - CMake e Ninja (portáteis);
      - LLVM 22;
      - Microsoft Visual Studio Build Tools 2026 com o pacote de C++.

      O launcher mostra o que vai instalar e pede confirmação antes. O LLVM e o
      Build Tools usam os instaladores oficiais e pedem permissão de
      administrador. Ao instalar o Build Tools, você aceita os termos de licença
      da Microsoft.
   3. **Recompile the game**: gera o C++ a partir do seu `default.xex` e compila.
      Leva de 20 a 60 minutos, dependendo do PC. O log fica em `recomp\build.log`.
3. Vá em **Play** e clique em **PLAY**.

Quando sair uma versão nova do launcher, o passo 3 pede para recompilar. Os
arquivos do jogo e as ferramentas continuam instalados.

Em **Settings** ficam:

- **Display:** tela cheia, VSync, contador de FPS e 30 ou 60 FPS.
- **Resolution and upscaling:** resolução (1x 720p, 2x 1440p, 3x 2160p),
  upscaler (FSR 3.1 ou XeSS) e qualidade (Native AA, Quality, Balanced,
  Performance, Ultra Perf.).
- **Language:** tradução pt-BR.
- **Startup:** **Start the game directly**. Com essa opção ligada, o launcher,
  o atalho e o Play do RecompLauncher vão direto para o jogo. Segure **Shift**
  ao abrir para ver o launcher de novo.
- **Saves:** onde os saves ficam.

As opções de vídeo são as mesmas do menu F2 do jogo, e mudar num lugar muda no outro.

### Pelo RecompLauncher

O Fable III Recompiled também funciona com o [RecompLauncher](https://recomplauncher.com).
Ele instala e atualiza o projeto e pede a sua ISO uma única vez, conferindo se é
o Fable III certo. Depois roda a preparação sozinho: extrai o disco, instala as
ferramentas de compilação e recompila o jogo. Na tela de preparação, marque a
opção do **Visual Studio Build Tools** para aceitar a licença da Microsoft.
Marque também a **tradução pt-BR**, se quiser. As opções do jogo (resolução,
upscaler, FPS, tela cheia, VSync, teclado e mouse, tradução) também aparecem na
página do jogo no RecompLauncher.
O botão Play abre a janela do launcher, com o botão PLAY. Para ir direto ao
jogo, ligue **Start the game directly** na aba Settings. Os saves entram nos backups
do launcher. Tudo isso vem do arquivo `recomplauncher.json`, que vai em cada
release.

> **"O Windows protegeu o computador"**: o launcher não tem assinatura digital
> paga, então o SmartScreen pode mostrar esse aviso. Clique em
> **Mais informações → Executar assim mesmo**. Se preferir, compile você mesmo a
> partir do código (abaixo).

## 💿 Arquivos do jogo

Esta seção é para quem compila a partir do código. O launcher faz os mesmos
passos para quem só quer jogar.

Você precisa do **Fable III para Xbox 360** em disco. O projeto foi desenvolvido
com a versão mundial multi-idioma
(`Fable III (World) (En,Zh,Ko,Pl,Ru,Cs,Hu,Sk)`). A compilação confere o
executável:

| Arquivo       | SHA-256                                                            |
|---------------|--------------------------------------------------------------------|
| `default.xex` | `fc725386570788ee08b72a3bff06cf8227c17922e322fe45860348dda31ddd54` |

Faça a imagem `.iso` do seu disco e extraia o conteúdo para a pasta `game`
deste repositório. Qualquer extrator de XISO serve, por exemplo o
[extract-xiso](https://github.com/XboxDev/extract-xiso):

```
extract-xiso -x "Fable III.iso" -d game
```

No final precisam existir `game\default.xex` e `game\data\`.

## 🛠️ Compilar a partir do código-fonte

Pré-requisitos (Windows 10/11 x64):

- **Visual Studio 2022 ou mais novo, ou o Build Tools**, com "Desenvolvimento
  para desktop com C++" (ferramentas MSVC x64 e o Windows SDK).
- **LLVM 22 ou mais novo** (clang/clang++/lld), no PATH ou em
  `C:\Program Files\LLVM`.
- **CMake 3.25+** e **Ninja**, no PATH.
- **Git** e **Python 3**, no PATH (só para preparar a ferramenta de codegen).

Depois, no PowerShell:

```
powershell -ExecutionPolicy Bypass -File build.ps1
```

O `build.ps1`:

1. Confere o `game\default.xex` ([tools/check_game.py](tools/check_game.py)).
2. Na primeira vez, clona o fork do SDK
   [himdo/rexglue-sdk](https://github.com/himdo/rexglue-sdk) no commit fixado,
   aplica o [`thirdparty/rexglue-sdk-fable3.patch`](thirdparty/rexglue-sdk-fable3.patch)
   e compila o SDK em `out\sdk` ([tools/setup_sdk.py](tools/setup_sdk.py)). Só o
   `rexglue.exe` (codegen) é usado.
3. Roda o `rexglue codegen` no manifesto. Isso gera `generated\default\`, com
   cerca de 580 arquivos C++ recompilados do `default.xex`, que nunca vão para o
   repositório.
4. Compila `out\build\native\fable3.exe` (o runtime nativo de `src\` mais o código
   gerado) e copia para junto dele as DLLs do FSR 3.1 e do XeSS.

A primeira compilação demora, porque o código recompilado é grande.

## 🎮 Rodar

```
powershell -ExecutionPolicy Bypass -File run.ps1
```

Isso inicia o `fable3.exe` com `--game game`. As opções de vídeo ficam no
`fable3.ini` e as de teclado e mouse no `fable3_input.ini`, ao lado do exe. O
log é o `fable3.log`, também ao lado do exe. Os saves ficam em
`Documentos\fable_3`, no mesmo lugar e formato das versões anteriores.

## 🎛️ Menu de vídeo, FPS e controles

### Menu de vídeo (F2)

Aperte **F2** durante o jogo. Tudo muda na hora, sem reiniciar, e é salvo
sozinho no `fable3.ini`.

- **Tela cheia** e **VSync**.
- **Mostrar FPS:** contador no canto superior direito.
- **Limite de FPS:** 30 (original) ou 60. A velocidade do jogo não muda.
- **Resolução:** 1x (720p), 2x (1440p) ou 3x (2160p). É o tamanho final da imagem.
- **Upscaler:** desligado, **AMD FSR 3.1** ou **Intel XeSS**, com a qualidade
  Native AA, Quality, Balanced, Performance ou Ultra Performance. O upscaler
  renderiza abaixo da resolução escolhida e reconstrói o detalhe. Para ganhar
  FPS, deixe a resolução em 1x e use FSR ou XeSS. Em 2x ou 3x com upscaler a
  imagem fica mais nítida, mas o jogo pesa mais que em 1x puro.

### Teclado e mouse (launcher, aba Controls)

O controle sempre funciona. Sem controle conectado, o teclado e o mouse
funcionam sempre. Para usar os dois ao mesmo tempo:

1. Abra o launcher e vá na aba **Controls**.
2. Ligue **Keyboard and mouse**.
3. Com **Mouse moves the camera** ligado, o mouse gira a câmera. O cursor fica
   preso no jogo; abra o menu F2 para soltá-lo. Ajuste a velocidade em **Mouse
   sensitivity**.
4. Em **Key mapping**, clique na tecla de um botão do controle e aperte a nova
   tecla ou botão do mouse. Clique direito limpa. Se a tecla já estava em outro
   botão, ela sai de lá. **Defaults** volta ao padrão.
5. Clique em **Play**. As mudanças valem ao abrir o jogo.

| Ação no Fable III | Botão | Teclado e mouse (padrão) |
| --- | --- | --- |
| Andar | Analógico esquerdo | W A S D |
| Câmera | Analógico direito | Mouse (ou setas) |
| Interagir, rolar, confirmar | A | E / Espaço |
| Magia, cancelar | B | Q / Backspace |
| Ataque corpo a corpo | X | Clique esquerdo |
| Ataque à distância | Y | Clique direito |
| Gatilhos | LT / RT | R / Shift |
| Bumpers | LB / RB | Z / C |
| Clique dos analógicos | L3 / R3 | V / botão do meio |
| Direcional | D-pad | 1 2 3 4 |
| Back / Start (Santuário) | Back / Start | Tab / Esc ou Enter |

F2, F3, F4, F7 e a crase ficam reservadas para os menus e não podem ser usadas.
O menu F2 solta o cursor do mouse.

## 🇧🇷 Tradução em português do Brasil

O jogo pode ser jogado com o texto em português do Brasil. Desde a 0.8.5 a
tradução ocupa o lugar do **inglês** e também o do **russo**: não é preciso trocar o
idioma do jogo, e quem já tinha escolhido russo por causa da tradução antiga
continua vendo português. As vozes continuam em inglês.

- **Launcher próprio:** aba **Settings**, card **Language**, ligue
  **Português do Brasil**.
- **RecompLauncher, primeira instalação:** marque **Install the Brazilian
  Portuguese translation** na tela de preparação.
- **RecompLauncher, quem só está atualizando:** na página do jogo, em
  **Language**, escolha **On (Português do Brasil)**. Vale a partir do próximo Play.

O release traz só os textos traduzidos. O arquivo de texto do jogo é montado no
seu PC a partir do seu próprio disco. O original fica guardado em
`recomp\translation`, e ao desligar a opção os textos e as fontes originais dos
dois idiomas voltam.

## 🚀 Launcher e releases

```
powershell -ExecutionPolicy Bypass -File package.ps1 -Sdk out\sdk\win-amd64
```

Gera em `out\dist` o zip do release e o `Fable3Launcher-X.Y.Z.exe` avulso. O
launcher leva um pacote embutido, montado pelo `launcher\make-payload.ps1`:

- `src.zip`: os arquivos do projeto, ou seja, `CMakeLists.txt`, o manifesto,
  as tabelas de switch, `src\`, `include\` e `thirdparty\`. Em `thirdparty\`
  ficam o FFmpeg (só o decodificador WMA Pro/XMA), o SIMDe e os headers e as DLLs do
  FSR 3.1 e do XeSS, com as licenças.
- `sdk.zip`: a ferramenta de codegen `rexglue.exe` e a `rexruntime.dll`.

**Nada do jogo é distribuído.** O launcher extrai o disco do jogador, roda o
`rexglue codegen` no `default.xex` dele e compila o resultado com os mesmos
passos do `build.ps1`, em `recomp\src\out\build\native`.

O launcher é feito em WPF com .NET 8 e publicado como um único arquivo
independente. O visual é feito só com formas vetoriais e fontes do Windows. O
`launcher\make-icon.ps1` desenha o ícone.

## 📁 Estrutura do repositório

| Caminho | O que é |
|---------|---------|
| `fable_3_manifest.toml` | Manifesto do codegen: setjmp/longjmp, limites de funções definidos à mão e funções que o jogo só chama por ponteiro. Cada entrada explica por que está lá. |
| `fable3_switch_tables.toml` | Tabelas de salto que o analisador não conseguiu resolver sozinho. |
| `src/` | Runtime nativo: kernel e XAM (`src/kernel`), memória, carregador de XEX e janela (`src/runtime`), áudio XMA (`src/audio`) e o renderizador D3D11 com tradutor de shaders Xenos→HLSL, escala de resolução e FSR 3.1/XeSS (`src/gpu`). |
| `include/` | Headers da ABI do código gerado (contexto PPC, intrínsecos), vindos do ReXGlue/Xenia (BSD). |
| `thirdparty/` | FFmpeg (subconjunto), SIMDe, FidelityFX (FSR 3.1) e XeSS, cada um com sua licença, e o patch do SDK. |
| `launcher/` | Launcher e instalador em WPF: extrai a imagem do disco (leitor XDVDFS), instala as ferramentas de compilação, recompila o jogo localmente, guarda as configurações e inicia o jogo. |
| `build.ps1`, `run.ps1` | Compilar e rodar a partir do código. |
| `package.ps1` | Gera o release em `out\dist`: o zip (launcher + `recomplauncher.json` + README) e o `Fable3Launcher-X.Y.Z.exe` avulso. |
| `recomplauncher.json` | Suporte ao RecompLauncher (vai na raiz de cada release). |
| `thirdparty/rexglue-sdk-fable3.patch` | Mudanças do Fable III no fork do SDK (o codegen vem dele), descritas em [docs/TECHNICAL.md](docs/TECHNICAL.md). |
| `legacy-rex/` | A versão anterior (até 0.6.3), que usava o runtime do SDK com GPU emulada. Só para referência. |
| `tools/setup_sdk.py`, `tools/check_game.py` | Auxiliares da compilação. |
| `tools/dev/` | Ferramentas de engenharia reversa: disassembler, scanners de funções faltando, captura de telas e captura do RenderDoc. |
| `tools/resolve_shaders/` | Patch dos fontes dos shaders de resolve portados do Xenia. |
| `tools/translation/` | Ferramentas para o texto `book.babel`, usadas no trabalho de tradução para pt-BR. |
| `docs/doacao.png` | QR code de doação. |
| `game/` | Os arquivos extraídos do seu jogo. Ignorada pelo git. |

---

## 💛 Apoie o projeto

O Fable III Recompiled é gratuito e de código aberto. Se ele foi útil para você
e quiser contribuir com qualquer valor, é só escanear o QR code abaixo. Toda
ajuda é bem-vinda!

<p align="center">
  <img src="docs/doacao.png" alt="QR code para doação" width="240">
</p>

---

## 📜 Créditos e avisos legais

- [ReXGlue SDK](https://github.com/rexglue/rexglue-sdk) e o
  [fork do Fable 2 Recomp](https://github.com/himdo/rexglue-sdk) sobre o qual
  este projeto é construído.
- [Xenia](https://github.com/xenia-project/xenia) e
  [Xenia Canary](https://github.com/xenia-canary/xenia-canary): referência para o
  comportamento da GPU Xenos e do kernel; o decodificador XMA foi portado do Canary.
- [AMD FidelityFX / FSR 3.1](https://github.com/GPUOpen-LibrariesAndSDKs/FidelityFX-SDK)
  e [Intel XeSS](https://github.com/intel/xess), redistribuídos conforme as licenças em
  `thirdparty/`. [FFmpeg](https://ffmpeg.org) (LGPL), [SIMDe](https://github.com/simd-everywhere/simde)
  e [Dear ImGui](https://github.com/ocornut/imgui) (menu F2).
- As anotações sobre o formato `book.babel` vêm do
  [fable3-turkce-yama](https://github.com/ZenBlack0/fable3-turkce-yama).
- Este projeto não é afiliado, associado ou endossado pela Microsoft ou pela
  Lionhead Studios. "Fable" é marca registrada da Microsoft.
- Nenhum arquivo do jogo ou outro material protegido por direitos autorais é
  distribuído neste repositório.
