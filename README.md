# Fable III Recompiled — Fable III nativo para Windows

<a href="https://recomplauncher.com"><picture><source media="(prefers-color-scheme: dark)" srcset="https://recomplauncher.com/assets/press/launcher/badge-light.svg"><img alt="Get it on RecompLauncher" src="https://recomplauncher.com/assets/press/launcher/badge-dark.svg" height="48"></picture></a>

Recompilação estática do **Fable III** (Xbox 360, title ID `4D5308D6`) para
Windows x64 nativo, usando o [ReXGlue SDK](https://github.com/rexglue/rexglue-sdk).
O código PowerPC do jogo é traduzido para C++ na hora da compilação pelo
`rexglue codegen`, guiado pelo [`fable_3_manifest.toml`](fable_3_manifest.toml).
A emulação da GPU é o backend Xenos/D3D12 do SDK, alinhado com o Xenia Canary.

Feito nos moldes do [Fable 2 Recomp](https://github.com/himdo/Fable-2-Recomp),
sobre o mesmo fork do SDK.

- **Nenhum arquivo do jogo incluído**: este repositório contém apenas código-fonte.
  Você precisa da sua própria cópia do jogo, a partir de um disco que você possui.
  Pedidos ou links de cópias piratas serão removidos.
- **Nada do jogo é distribuído, nem compilado**: o jogo é recompilado **no seu PC,
  a partir do seu disco**. O instalador não traz nenhum código do jogo.
- **Instalador gráfico**: extrai a sua ISO, instala as ferramentas de compilação
  e recompila o jogo, com barra de progresso.

---

## 🚧 Situação atual

Em desenvolvimento. O jogo inicia, roda a introdução e chega às primeiras áreas.
Problemas conhecidos:

- Algumas funções que o jogo só chama por ponteiro ainda podem faltar no
  manifesto. Nesse caso o jogo fecha com
  `Call to invalid or unregistered function at guest address 0x...` no log.
  Abra uma issue com o endereço e o que você estava fazendo.
- Algumas sombras podem ficar escuras demais, por exemplo a escada do jardim
  no começo.
- A partir da ponte do castelo, alguns lightmaps aparecem com blocos verdes ou
  brancos. O Xenia Canary tem o mesmo problema.
- Só o renderizador D3D12 está configurado.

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

Em **Settings** ficam as opções de vídeo: tela cheia, tela cheia exclusiva,
VSync e filtro de textura. Elas são salvas ao lado do launcher e passadas para o
jogo toda vez que ele inicia.

### Pelo RecompLauncher

O Fable III Recompiled também funciona com o [RecompLauncher](https://recomplauncher.com).
Ele instala e atualiza o projeto e pede a sua ISO uma única vez, conferindo se é
o Fable III certo. Depois roda a preparação sozinho: extrai o disco, instala as
ferramentas de compilação e recompila o jogo. Na tela de preparação, marque a
opção do **Visual Studio Build Tools** para aceitar a licença da Microsoft.
Marque também a **tradução pt-BR**, se quiser. As opções do jogo (resolução,
tela cheia, VSync, filtro, FPS, teclado e mouse, tradução) também aparecem na
página do jogo no RecompLauncher.
Depois disso, o jogo abre direto pelo botão Play. Os saves entram nos backups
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
  `C:\Program Files\LLVM`. A STL do MSVC 14.52 ou mais novo recusa Clang antigo.
- **CMake 3.25+** e **Ninja**, no PATH.
- **Git** e **Python 3**, no PATH.
- Internet na primeira compilação, para baixar o SDK.

Depois, num prompt de comando normal:

```
build.cmd            :: RelWithDebInfo, otimizado e com símbolos (padrão)
build.cmd -release   :: Release
```

Na primeira vez, o `build.cmd`:

1. Confere o `game\default.xex` ([tools/check_game.py](tools/check_game.py)).
2. Clona o fork do SDK
   [himdo/rexglue-sdk](https://github.com/himdo/rexglue-sdk) no commit fixado,
   em `thirdparty\rexglue-sdk`, aplica o
   [`thirdparty/rexglue-sdk-fable3.patch`](thirdparty/rexglue-sdk-fable3.patch),
   compila o SDK e o deixa em `out\sdk` (veja
   [tools/setup_sdk.py](tools/setup_sdk.py)). As compilações seguintes
   reaproveitam esse SDK.
3. Roda o `rexglue codegen` no manifesto. Isso gera a pasta `generated\`, com
   cerca de 250 arquivos C++ recompilados do `default.xex`, que nunca vão para o
   repositório.
4. Compila o `out\build\<preset>\fable_3.exe` e copia o `config\fable_3.toml` e
   o plugin de GPU `rexgpu-xenos.dll` para junto dele.

A primeira compilação demora, porque o código recompilado é grande.

O Git só é necessário para compilar a partir do código: o
`tools/setup_sdk.py` clona o fork do SDK com seus ~20 submódulos e aplica o
patch do Fable III. Quem usa o instalador nunca precisa do Git.

## 🎮 Rodar

```
run.cmd
```

Isso inicia o `fable_3.exe` em janela, com `--game_data_root=game`. As
configurações de execução ficam em [`config/fable_3.toml`](config/fable_3.toml):
a compilação copia o arquivo para junto do exe, e parâmetros de linha de
comando têm prioridade sobre ele. O log é o `fable_3.log`, ao lado do exe. Os
saves e o cache de shaders ficam em `Documentos\fable_3`.

## 🎛️ Menu de vídeo, FPS e controles

### Menu de vídeo (F2)

Aperte **F2** durante o jogo. O menu ocupa a esquerda da tela e o jogo continua
visível à direita, para você ver cada mudança. Aperte F2 de novo para fechar.
Tudo é salvo sozinho no `fable_3.toml`.

- **Tela cheia:** liga e desliga na hora.
- **Mostrar FPS:** contador no canto superior direito, visível também em tela
  cheia. Fica dourado a 57 FPS ou mais e muda de cor quando cai.
- **Filtro de imagem:** muda na hora.
  - *Suave:* bilinear, sem filtro.
  - *Nítido:* AMD CAS, com controle de nitidez.
  - *FSR 1:* AMD FSR 1, melhor para ampliar 720p para telas maiores.
- **Resolução interna:** 720p (1x), 1440p (2x) ou 2160p (3x). Vale a partir do
  próximo início do jogo.
  - Para aplicar já, clique em **Reiniciar agora** e depois em **Confirmar
    reinício**. O jogo fecha e abre de novo sozinho, na nova resolução.
  - O progresso desde o último save é perdido. Salve antes.
  - Numa tela 1080p, 1440p fica mais nítido (supersampling). Se o PC for fraco,
    use 720p com FSR 1.

### Teclado e mouse (launcher, aba Controls)

O controle sempre funciona. Para jogar também com teclado e mouse, ao mesmo
tempo:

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

## 🇧🇷 Tradução em português do Brasil

O jogo pode ser jogado com o texto em português do Brasil. A tradução ocupa o
lugar do idioma **russo**: com ela ligada, escolha **Russo** nas opções do jogo.

- **Launcher próprio:** aba **Settings**, card **Language**, ligue
  **Brazilian Portuguese translation**.
- **RecompLauncher, primeira instalação:** marque **Install the Brazilian
  Portuguese translation** na tela de preparação.
- **RecompLauncher, quem só está atualizando:** na página do jogo, em
  **Language**, escolha **On (Português do Brasil)**. Vale a partir do próximo Play.

O release traz só os textos traduzidos. O arquivo de texto do jogo é montado no
seu PC a partir do seu próprio disco. O original fica guardado em
`recomp	ranslation`, e ao desligar a opção ele volta.

**Já começou um jogo?** Inicie um **novo jogo**. Na seleção de gênero, vá em
**Opções** e troque o idioma para **Russo**. Depois de iniciar, carregue o seu
save principal e continue jogando em português.

## 🚀 Launcher e releases

```
build.cmd        :: uma vez: baixa, aplica o patch e prepara o SDK em out\sdk\win-amd64
package.cmd      :: out\dist\Fable3Launcher.exe, o único arquivo de um release
```

O arquivo do release é o launcher com um pacote embutido, montado pelo
`launcher\make-payload.ps1`. O pacote tem duas partes:

- `src.zip`: os arquivos do projeto, ou seja, o manifesto, as tabelas de switch,
  os arquivos do CMake, `src\` e `config\`.
- `sdk.zip`: o SDK com o patch, já compilado. Traz as DLLs do runtime e do
  plugin de GPU, as bibliotecas, os headers, o pacote do CMake e a ferramenta
  de codegen `rexglue`.

**Nada do jogo é distribuído.** O launcher extrai o disco do jogador, roda o
`rexglue codegen` no `default.xex` dele e compila o resultado com os mesmos
passos do `build.cmd`. A pasta de trabalho é
`recomp\src\out\build\win-amd64-release`. O SDK foi compilado com o MSVC 14.52 e
o clang 22, então o launcher exige o MSVC 14.52 ou mais novo: bibliotecas
estáticas de um MSVC mais novo não podem ser linkadas por um mais antigo.

O launcher é feito em WPF com .NET 8 e publicado como um único arquivo
independente, de cerca de 90 MB. O visual é feito só com formas vetoriais e
fontes do Windows. O `launcher\make-icon.ps1` desenha o ícone.

## 📁 Estrutura do repositório

| Caminho | O que é |
|---------|---------|
| `fable_3_manifest.toml` | Manifesto do codegen: setjmp/longjmp, limites de funções definidos à mão e funções que o jogo só chama por ponteiro. Cada entrada explica por que está lá. |
| `fable3_switch_tables.toml` | Tabelas de salto que o analisador não conseguiu resolver sozinho. |
| `src/` | Aplicativo host, um `rex::ReXApp` simples que seleciona o plugin de GPU Xenos. |
| `launcher/` | Launcher e instalador em WPF: extrai a imagem do disco (leitor XDVDFS), instala as ferramentas de compilação, recompila o jogo localmente, guarda as configurações e inicia o jogo. |
| `package.cmd` | Gera o release em `out\dist`: o zip (launcher + `recomplauncher.json` + README) e o `Fable3Launcher-X.Y.Z.exe` avulso. |
| `recomplauncher.json` | Suporte ao RecompLauncher (vai na raiz de cada release). |
| `config/fable_3.toml` | Configurações de execução (as cvars do SDK). |
| `thirdparty/rexglue-sdk-fable3.patch` | Mudanças do Fable III no fork do SDK, descritas em [docs/TECHNICAL.md](docs/TECHNICAL.md). |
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
  [Xenia Canary](https://github.com/xenia-canary/xenia-canary): o código de GPU
  (tradutor de shaders DXBC e shaders de resolve) foi portado do Canary 8db8b2e.
- As anotações sobre o formato `book.babel` vêm do
  [fable3-turkce-yama](https://github.com/ZenBlack0/fable3-turkce-yama).
- Este projeto não é afiliado, associado ou endossado pela Microsoft ou pela
  Lionhead Studios. "Fable" é marca registrada da Microsoft.
- Nenhum arquivo do jogo ou outro material protegido por direitos autorais é
  distribuído neste repositório.
