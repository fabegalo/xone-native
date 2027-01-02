# xone-native

[English](README.md) · [Tutorial](https://fabegalo.github.io/native-projects/pt-br/tutorials/#xone-native) · [Resultados](STATUS.md)

Explore software do Xbox One no Windows x64 com a dashboard original do console, um inspetor de arquivos e o ambiente experimental xone-era.

<p align="center">
  <img src="docs/assets/screenshots/sonic-mania-angel-island.png" alt="Sonic e Tails em Angel Island em Sonic Mania" width="49%" />
  <img src="docs/assets/screenshots/forza-horizon-2-coast.png" alt="Lamborghini a caminho de um túnel em Forza Horizon 2" width="49%" />
</p>

*Sonic Mania e Forza Horizon 2 em execução no xone-era em 24 de dezembro de 2026.*

## Estado atual

A inicialização do SystemOS original e a jogabilidade de títulos comerciais seguem em pesquisa. A [prévia técnica para Windows x64](https://github.com/fabegalo/xone-native/releases) está disponível para download.

## Compilar a partir do código-fonte

A compilação usa Python 3.12+ para baixar e verificar o CMake e o CTest 4.5.2 da Kitware em `.local/toolchains`. Para compilar offline, coloque ali o arquivo oficial do CMake para sua plataforma. O launcher distribuído dispensa essas ferramentas de compilação.

No Windows x64, use PowerShell 7, Ninja e as ferramentas C++ do Visual Studio com o SDK do Windows. O script baixa e verifica o LLVM 23.1.7.

```powershell
./tools/build-windows.ps1
python tools/bootstrap_cmake.py ctest --test-dir build-clang --output-on-failure
```

No Linux e no macOS, compile o inspetor somente leitura com um compilador C++20.

```sh
python3 tools/bootstrap_cmake.py cmake -S . -B build -DCMAKE_BUILD_TYPE=Release
python3 tools/bootstrap_cmake.py cmake --build build --config Release
python3 tools/bootstrap_cmake.py ctest --test-dir build -C Release --output-on-failure
```

Analise somente arquivos que você possui legalmente e está autorizado a examinar:

```sh
./build/xone-native inspect /caminho/para/system.xvd --json
./build/xone-native inspect /caminho/para/componente.exe
```

No Windows, use `build-clang/xone-native.exe`. O inspetor **não** copia, extrai, descriptografa, autentica, modifica nem executa o arquivo. Identificar PE32+ sozinho não comprova que o binário pertence ao Xbox One.


Use somente arquivos que você tem autorização para usar. O projeto não inclui jogos, firmware do console ou chaves.

### Dashboard original

A dashboard original do Xbox One roda a partir dos arquivos de console que você mesmo extraiu. É preciso Windows 11 x64 com o Modo de Desenvolvedor ligado. O launcher inclui o Python na pasta `tools/` ao lado do executável. Prepare uma vez, escolha um perfil e adicione pastas com pacotes de títulos extraídos (cada um com seu `AppxManifest.xml`):

```sh
.\tools\python\python.exe -I -B .\tools\systemos_shell.py /caminho/para/Xbox-extraido
xone-native profile "Jogador"
xone-native import /caminho/para/jogos
xone-native
```

O `xone-launcher` faz o mesmo por uma janela: adiciona jogos, escolhe o perfil, prepara a dash, escolhe o driver gráfico e inicia um jogo pela dash.

Os títulos iniciam pela dashboard através do `xone-era`, que precisa estar compilado ao lado do `xone-native` (Windows x64), e permanecem na pasta de origem. O botão Guia abre o Guide original do console sobre a dashboard ou o título em execução; "Início", nele, ou Home no teclado, volta para a dashboard. Contas, rede e loja não funcionam. Perfis, biblioteca e saves ficam em `%LOCALAPPDATA%\xone-native` (altere com `XONE_NATIVE_HOME`).

[Documentação](docs/README.md) · [Progresso](docs/M1-STATUS.md) · [Contribuir](CONTRIBUTING.md)

O código original do xone-native usa [BSD-3-Clause](LICENSE). Dependências externas mantêm as próprias licenças; nenhuma é incorporada ao código do M0. Referências: [Xbox One Research](https://github.com/xboxoneresearch/wiki), [WinDurango](https://github.com/WinDurango/WinDurango) e documentação pública do [Azimuth](https://almost-there-games.itch.io/azimuth). O código-fonte do Azimuth não está disponível para reutilização aqui. O [x360-native](https://github.com/fabegalo/x360-native) é um projeto independente que inspira a proposta.
