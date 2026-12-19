# xone-native

[English](README.md) · [Tutorial](https://fabegalo.github.io/native-projects/pt-br/tutorials/#xone-native) · [Resultados](STATUS.md)

Explore software do Xbox One no Windows x64 com uma dashboard local, um inspetor de arquivos e o ambiente experimental xone-era.

<p align="center">
  <img src="docs/assets/screenshots/sonic-mania-title.png" alt="Tela inicial de Sonic Mania" width="49%" />
  <img src="docs/assets/screenshots/forza-horizon-2-title.webp" alt="Tela inicial de Forza Horizon 2" width="49%" />
</p>

<p align="center">
  <img src="docs/assets/screenshots/local-dashboard-home.png" alt="Dashboard local após suspender um título" width="760" />
</p>

*Sonic Mania e Forza Horizon 2 chegaram às telas de título pelo xone-era. A dashboard local exibida abaixo é uma recriação.*

## Estado atual

A inicialização do SystemOS original e a jogabilidade de títulos comerciais seguem em pesquisa. Por enquanto, é preciso compilar o projeto.

## Experimente o inspetor M0

O inspetor somente leitura é uma **ferramenta para desenvolvedores** disponível junto da dashboard local. É necessário CMake e compilador C++20. Na raiz do repositório:

```sh
cmake -S . -B build -DCMAKE_BUILD_TYPE=Release
cmake --build build --config Release
ctest --test-dir build -C Release --output-on-failure
```

Analise somente arquivos que você possui legalmente e está autorizado a examinar:

```sh
./build/xone-native inspect /caminho/para/system.xvd --json
./build/xone-native inspect /caminho/para/componente.exe
```

No Windows, com gerador multiconfiguração, o executável normalmente fica em `build\Release\xone-native.exe`; confirme o diretório de saída do gerador. O inspetor **não** copia, extrai, descriptografa, autentica, modifica nem executa o arquivo. Identificar PE32+ sozinho não comprova que o binário pertence ao Xbox One.

**Não existem Releases para usuários** neste estágio. O arquivo de código-fonte do GitHub não é um aplicativo jogável.


Use somente arquivos que você tem autorização para usar. O projeto não inclui jogos, firmware do console ou chaves.

### Dashboard local

Execute `xone-native` sem argumentos (ou `xone-native dashboard`). Crie um perfil local e use **Meus jogos e apps → Importar pasta** para escolher uma pasta com pacotes de títulos extraídos (cada um com seu `AppxManifest.xml`). Os títulos iniciam pelo `xone-era`, que precisa estar compilado ao lado do `xone-native` (MSVC x64). Teclado: setas, Enter = A, Esc = B, F2 = Menu, Del = X, Home = Guia (Ctrl+Home quando um título tem o foco), PageUp/PageDown = bumpers, `[`/`]` = LT/RT (RT vai aos Fixados). Um título que não inicia mostra o erro real do runtime. Perfis, configurações, biblioteca e saves ficam em `%LOCALAPPDATA%\xone-native` (altere com `XONE_NATIVE_HOME`).

[Documentação](docs/README.md) · [Progresso](docs/M1-STATUS.md) · [Contribuir](CONTRIBUTING.md)

O código original do xone-native usa [BSD-3-Clause](LICENSE). Dependências externas mantêm as próprias licenças; nenhuma é incorporada ao código do M0. Referências: [Xbox One Research](https://github.com/xboxoneresearch/wiki), [WinDurango](https://github.com/WinDurango/WinDurango) e documentação pública do [Azimuth](https://almost-there-games.itch.io/azimuth). O código-fonte do Azimuth não está disponível para reutilização aqui. O [x360-native](https://github.com/fabegalo/x360-native) é um projeto independente que inspira a proposta.
