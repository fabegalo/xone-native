# xone-native

[English](README.md) Â· [Tutorial](https://fabegalo.github.io/native-projects/pt-br/tutorials/#xone-native) Â· [Resultados](STATUS.md)

Explore software do Xbox One no Windows x64 com a dashboard original do console, um inspetor de arquivos e o ambiente experimental xone-era.

<p align="center">
  <img src="docs/assets/screenshots/sonic-mania-title.png" alt="Tela inicial de Sonic Mania" width="49%" />
  <img src="docs/assets/screenshots/forza-horizon-2-title.webp" alt="Tela inicial de Forza Horizon 2" width="49%" />
</p>

*Sonic Mania e Forza Horizon 2 chegaram Ã s telas de tÃ­tulo pelo xone-era.*

## Estado atual

A inicializaÃ§Ã£o do SystemOS original e a jogabilidade de tÃ­tulos comerciais seguem em pesquisa. Por enquanto, Ã© preciso compilar o projeto.

## Experimente o inspetor M0

O inspetor somente leitura Ã© uma **ferramenta para desenvolvedores** disponÃ­vel junto da dashboard. Ã‰ necessÃ¡rio CMake e compilador C++20. Na raiz do repositÃ³rio:

```sh
cmake -S . -B build -DCMAKE_BUILD_TYPE=Release
cmake --build build --config Release
ctest --test-dir build -C Release --output-on-failure
```

Analise somente arquivos que vocÃª possui legalmente e estÃ¡ autorizado a examinar:

```sh
./build/xone-native inspect /caminho/para/system.xvd --json
./build/xone-native inspect /caminho/para/componente.exe
```

No Windows, com gerador multiconfiguraÃ§Ã£o, o executÃ¡vel normalmente fica em `build\Release\xone-native.exe`; confirme o diretÃ³rio de saÃ­da do gerador. O inspetor **nÃ£o** copia, extrai, descriptografa, autentica, modifica nem executa o arquivo. Identificar PE32+ sozinho nÃ£o comprova que o binÃ¡rio pertence ao Xbox One.

**NÃ£o existem Releases para usuÃ¡rios** neste estÃ¡gio. O arquivo de cÃ³digo-fonte do GitHub nÃ£o Ã© um aplicativo jogÃ¡vel.


Use somente arquivos que vocÃª tem autorizaÃ§Ã£o para usar. O projeto nÃ£o inclui jogos, firmware do console ou chaves.

### Dashboard original

A dashboard original do Xbox One roda a partir dos arquivos de console que vocÃª mesmo extraiu. Ã‰ preciso Windows 11 x64 com o Modo de Desenvolvedor ligado. O launcher inclui o Python na pasta `tools/` ao lado do executÃ¡vel. Prepare uma vez, escolha um perfil e adicione pastas com pacotes de tÃ­tulos extraÃ­dos (cada um com seu `AppxManifest.xml`):

```sh
.\tools\python\python.exe -I -B .\tools\systemos_shell.py /caminho/para/Xbox-extraido
xone-native profile "Jogador"
xone-native import /caminho/para/jogos
xone-native
```

O `xone-launcher` faz o mesmo por uma janela: adiciona jogos, escolhe o perfil, prepara a dash, escolhe o driver grÃ¡fico e inicia um jogo pela dash.

Os tÃ­tulos iniciam pela dashboard atravÃ©s do `xone-era`, que precisa estar compilado ao lado do `xone-native` (MSVC x64), e permanecem na pasta de origem. O botÃ£o Guia abre o Guide original do console sobre a dashboard ou o tÃ­tulo em execuÃ§Ã£o; "InÃ­cio", nele, ou Home no teclado, volta para a dashboard. Contas, rede e loja nÃ£o funcionam. Perfis, biblioteca e saves ficam em `%LOCALAPPDATA%\xone-native` (altere com `XONE_NATIVE_HOME`).

[DocumentaÃ§Ã£o](docs/README.md) Â· [Progresso](docs/M1-STATUS.md) Â· [Contribuir](CONTRIBUTING.md)

O cÃ³digo original do xone-native usa [BSD-3-Clause](LICENSE). DependÃªncias externas mantÃªm as prÃ³prias licenÃ§as; nenhuma Ã© incorporada ao cÃ³digo do M0. ReferÃªncias: [Xbox One Research](https://github.com/xboxoneresearch/wiki), [WinDurango](https://github.com/WinDurango/WinDurango) e documentaÃ§Ã£o pÃºblica do [Azimuth](https://almost-there-games.itch.io/azimuth). O cÃ³digo-fonte do Azimuth nÃ£o estÃ¡ disponÃ­vel para reutilizaÃ§Ã£o aqui. O [x360-native](https://github.com/fabegalo/x360-native) Ã© um projeto independente que inspira a proposta.
