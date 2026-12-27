# STATUS — xone-native

## Estado atual — 2026-12-13

O objetivo é gameplay em Fidelity. A captura offline saiu do runtime em `37da504` após a recusa de um alias misto no FH2. O histórico e o motivo estão em [NEXT-TASK](docs/NEXT-TASK.md). O teste de referência é o título com entrada, som e imagem. A primeira meta de fluidez é superar 5 FPS sustentados. Verificar também a velocidade da simulação.

### Dash original em 22/12

`python tools/systemos_shell.py <dump>/Xbox` prepara a dash 2111.0.2109.24002 com prova por hash. Depois disso `xone-native` sem argumentos a abre direto no Windows em cerca de 3 s, registrada no lugar como pacote de desenvolvimento do usuário (Modo de Desenvolvedor, sem certificado). O convidado Windows Sandbox e a recriação local foram removidos. Perfil e biblioteca ficam na linha de comando e no launcher.

O compositor original do console (`XboxUIChrome`) é o único modo de tela: roda dentro do `xone-native`, desenha em uma janela de tela cheia e abre a dash pela própria sequência de partida, que recebe de nós só o aviso de console pronto e a resposta de que a configuração inicial já foi feita (`OOBEState`). A dash, o Guide e as Configurações originais são três pacotes registrados só para o usuário, listados em `console_applications` (`compositor.h`). As janelas que o Windows cria para eles são comuns, no tamanho da tela e fora da área visível, porque o Windows oculta os outros aplicativos atrás de um UWP em tela cheia. A da dash tem a única entrada na barra de tarefas e no Alt+Tab. O jogo é uma janela filha acima da cena. Home no teclado volta à dash, o bloco volta ao jogo em execução, e fechar a janela da sessão suspende e encerra o título. O mouse não chega à dash. Registro em `logs/compositor.log`.

Pelo `xone-native`, com teclado e saves separados, passaram: dash, Sonic Mania, Home, navegação e volta ao mesmo jogo; FH2 até os logotipos de abertura e volta; Alt+Tab da Home e do jogo; segunda abertura recusada; dash fechada por fora; e encerramento forçado sem deixar a dash oculta. Com o estágio instalado passaram a abertura, a navegação e o fechamento.

São originais a dash, `XboxUI.Api.dll`, `Xbox.Shell.Api.dll`, `Xbox.Shell.OneStoreServices.dll` e, em `XboxUI.Chrome.dll`, o compositor e o servidor de lançamentos `ApplicationManagementServer`. Como no console, o próprio compositor cria e registra o servidor, e a dash o chama de outro processo pela biblioteca original `xosproxy.dll`. O servidor confere quem pede, consulta o pacote e pede a ativação. Pela mesma via são entregues o `GuideManager`, o `StartViewManager`, o `BackstackManager` e o `TCUIStateManager` do compositor. O Guide usa este último para se fechar com B. Os avisos do console chegam aos dois aplicativos pelas classes originais `WnfUtil` e `WnfManager`. São nossos:

- a entrega da conexão: as referências vão à dash por arquivos `.ref` da pasta temporária do pacote, e a biblioteca é registrada só nos dois processos (`console_proxy.h`). Nada é publicado no Windows, e o COM do `xone-native` só admite o próprio usuário, o sistema, administradores e o contêiner da dash;
- a ativação de títulos ERA, entregue ao `xone-era` (`compositor_server.cpp`). Fora a dash, o Guide e as Configurações, os aplicativos do console não estão instalados e recebem `0x80073CF1`, sem abrir um aplicativo de mesmo nome do Windows;
- o transporte dos avisos do console, que o Windows não tem: eles ficam em arquivos `.state` de uma pasta só, `console`, e `provider_state.cpp` os entrega à biblioteca original. O compositor e os três aplicativos leem e gravam ali (`console_state.h`). Só nomes exclusivos do console passam, e nada é publicado no Windows. O estado da rede, que ninguém grava ainda, é respondido como desconectado;
- a resposta de `\\.\XVmCtrl`, sempre sem título carregado. Não há `eracontrol.exe` nem hypervisor.

O compositor usa também `CoreShell.dll`, `CoreUIComponents.dll`, `WindowManagement.dll` e outras cinco bibliotecas originais, copiadas para `systemos/compositor` e aceitas somente com o SHA-256 desta versão, porque `compositor_*.cpp` depende de posições internas delas. Elas se falam por um registrador de mensagens privado do processo. São nossos: a janela como alvo de tela; a imagem viva da dash e do Guide, pela miniatura compartilhada do DWM, já que `GetNavigationWindowVisual` não existe no Windows; o número de host, o aviso de ativação e o aviso de que a janela desenhou; e respostas locais para foco, teclas de atalho, energia, ciclo de vida de processos, conta, `XVmCtrl`, família de dispositivo e opções do registro. Pedidos que mudariam o Windows do usuário são recusados. Faltam a imagem de abertura e o teclado virtual (`XboxSip`).

Outras 45 classes de configurações e utilidades (`ConsoleProperties`, `LiveSettingGenerics`, `NarratorProperties`, `WnfManager`, sons, volume e outras) são as originais de `Xbox.Shell.Api.dll`, nos três aplicativos. Região, idioma, fuso e relógio de 24 horas vêm dela. A biblioteca roda sem alteração, e seis coisas que ela pede são respondidas por nós (`provider_state.cpp` e `provider_settings.cpp`):

- ela só atende pacotes que declaram `shellExperience`. A dash e o Guide originais declaram, a cópia registrada não pode, e a declaração original é informada;
- ela grava configurações em chaves do console (`Software\Microsoft\Durango`, `System\XConfig`). Elas ficam em `console/settings.hiv`, um registro só para o compositor e os três aplicativos, como no console, e o registro do usuário nunca é escrito. A biblioteca original vigia essas chaves. Medido em 23/12: um valor gravado por outro processo é relido pela dash e pelo Guide no mesmo milissegundo, e o que se muda nas Configurações continua lá depois de fechar e abrir. Valores numéricos de `System\XConfig` que ninguém gravou valem zero;
- sem o processador de segurança (`\\.\pspsra`), a região do disco segue o caminho alternativo da própria biblioteca;
- ela não alcança serviços do Windows. `XboxPackageManager` e `XblAuthManager` existem aqui com o mesmo nome e guardam as instalações e a conta Xbox do usuário, por isso são recusados;
- ela mudaria o Windows do usuário: fuso, região, idiomas, nome do computador, alto contraste e botões do mouse. Esses pedidos são recusados, também os de `consoleglobalization.dll`, então a escolha não vale;
- dentro do isolamento de aplicativo ela só pede os sons à interface do sistema (`XboxUI.exe`), que não roda aqui. Respondemos que está fora dele, e ela mesma toca os arquivos originais de `Windows\Media\Audio`, copiados para cada pacote.

Os sons de navegação são do XAML do Windows (`ElementSoundPlayer`), que no console vem ligado e num PC vem mudo. O provedor (`provider_xaml.cpp`) aplica o padrão do console quando o aplicativo não escolheu, e mantém as listas suspensas dentro da imagem do aplicativo, porque o Windows as abriria em janelas próprias, que a cena não mostra. Medido por processo: foco, abertura da dash (`DashLoad`) e troca de página do Guide soam. Os sons de navegação são os do Windows, um pouco diferentes dos do disco do console.

Continuam nossas 82 classes do sistema para a dash, 76 para o Guide e 75 para as Configurações, com valores vazios ou locais. Sete delas existem porque a biblioteca original as pede a serviços do console. As de instalação de conteúdo e a do modo quiosque ficaram de fora da troca por dependerem de serviços. Pelo `Launcher`, lançamento por protocolo devolve `0x80040154`.

O jogo é avisado de que está ativo quando ganha a tela e de que deixou de estar quando o Guide ou a Home a tomam (`update_session_activation`). O Windows só manda `WM_ACTIVATE` a janelas principais, e o jogo aqui é uma janela filha. Sem o aviso, o FH2 reabria o menu de pausa a cada vez que ele era fechado: ele guarda o último estado recebido e pausa enquanto não estiver ativo.

O botão Xbox segue o caminho original: `compositor_services.cpp` faz o papel do driver `\\.\XboxGIP_Admin` com a leitura do XInput, o `NexusHandler` reconhece o toque, o `GuideManager` avisa o aplicativo original `Xbox.Guide`, já carregado, e o painel entra. A janela do Guide sai da moldura do Windows, que pintaria o fundo transparente dela (`release_content`), e só fica visível enquanto ele está aberto. Sobre um título, a cena do compositor passa para cima da janela do jogo, sem a dash nem o fundo preto (`cover_title`), e o jogo continua rodando sem receber o controle.

Com botão simulado e teclado passaram: abrir, navegar, fechar com B ou com o botão e reabrir, sobre a dash e sobre o FH2; "Início" a partir da dash e do jogo; abrir Sonic Mania e FH2 pelo Guide, que se fecha quando o jogo começa; Alt+Tab com o Guide aberto e a volta a ele. "Assistência", "Ligar/Desligar", perfil e as abas sociais do Guide não foram validados.

Antes do Guide original, um controle de Xbox 360 voltava do Sonic para a Home pelo botão e o A no bloco retomava a mesma sessão. Falta repetir com o controle físico. O menu de opções de um jogo (botão Menu) abre: o servidor só responde a pacotes com a capacidade `shellExperience`, que a dash original declara e o Windows não aceita na cópia registrada, então `compositor_application.cpp` informa ao servidor essa declaração, somente para a dash. Antes disso, A depois de Menu derrubava a dash. O menu ainda não oferece sair do jogo, porque o servidor não acompanha os títulos ERA. Falta validar o controle durante o jogo e a abertura pelo Explorer. Perfil, rede e os ícones de Game Pass e Store não funcionam.

As Configurações originais (`Microsoft.Xbox.Settings`) abrem pelo bloco da Home desde 23/12, pelo servidor de lançamentos do compositor e sem código próprio para esse bloco. As seis seções aparecem em português, e a página Personalização abre e volta com B. A preparação junta ao pacote o `Microsoft.UI.Xaml.2.6` do próprio dump, e `provider_resources.cpp` carrega o índice de recursos dele. "Configurações de rede" não abre, porque no console é outro aplicativo (`Xbox.NetworkTroubleshooter`), que não está registrado. Abrem também Informações do console, Hora, Idioma e localidade, Notificações, Narrador e Alto contraste, com as listas. As demais páginas não foram validadas. Opções que abrem outro aplicativo do console por protocolo, como "Posição padrão das notificações", mostram o aviso do Windows que oferece a Store.

- Voltar com B na primeira tela: o aplicativo chama `Launcher.NavigateBackAsync`, e o provedor passa o pedido ao `ApplicationManagement.NavigateBack` original. O servidor só atende o aplicativo em foco, que o compositor informa por `SetFocusedApplication`.
- Pelo Guide: o servidor pergunta a `ProtocolQuery` quem atende `settings://`. O catálogo responde com os protocolos dos manifestos originais. As cópias registradas não os declaram, para não tomar os links do Windows, e por isso o aplicativo abre sempre na primeira tela, não na página pedida.
- Sobre um título: abrir um aplicativo do console leva a tela ao sistema, como a Home, e o título continua em segundo plano (`take_opened`). O bloco retoma a mesma sessão.
- Quando o processo cai: a Home volta à frente, e o aplicativo abre de novo com outro número de host, como cada abertura no console (`leave`, `renew`).

Passaram, com teclado e botão Xbox simulado: abrir pela Home e pelo Guide, sobre a dash e sobre o FH2; voltar com B; reabrir; Alt+Tab e volta. Falta repetir com o controle físico.

### Launcher de gerenciamento em 24/12

`xone-launcher.exe` é a janela de gerenciamento, separada da dash. Ela é desenhada pelo XAML do Windows (`Windows.UI.Xaml`), a mesma tecnologia da dash original, dentro de uma janela comum. Não registra pacote e não traz biblioteca nova. O projeto de referência usa uma interface própria em Direct3D 12 com DirectWrite, que não foi adotada.

- **Jogos:** adicionar pasta, ver a arte do pacote, jogar, abrir a pasta dos saves e remover da lista, sem tocar nos arquivos.
- **Perfis:** criar e escolher.
- **Sistema:** abrir e preparar a dash, ligar o driver gráfico original, sons e idioma.

"Jogar" executa `xone-native play <jogo>`: a dash original abre, e o próprio servidor de lançamentos do console recebe o pedido, como quando ela mesma abre um jogo. A opção do driver fica no estado do console (`graphics_driver`, no driver original por padrão desde 27/12; o valor antigo, que só registrava o padrão de antes, não é lido) e vale também para os jogos abertos pela dash; uma `XONE_ERA_ORIGINAL_DRIVER` já definida tem prioridade. Ao abrir, o launcher confere de novo os jogos que uma versão anterior marcou como incompletos: era o caso do FH2, que hoje carrega inteiro. Com a dash aberta, ele não altera nada.

Testado em pastas de dados separadas: criar perfil, adicionar e remover o Sonic Mania, trocar idioma, navegar por teclado, preparar a dash pela janela e abrir o Sonic pelo launcher, também com o driver original, até a tela de título, com a volta ao launcher ao fechar. O controle é lido pelo XInput e ainda não foi testado com um controle físico. Os modos Fiel e Enhanced entram aqui quando existirem.

### Bibliotecas originais nos jogos em 22/12

No console, cada jogo roda em uma máquina virtual própria, com o sistema que vem no pacote dele (`EmbeddedXvd/Windows/System32` e o núcleo `era.vbi`). O disco do console só carrega essa máquina (`eracontrol.exe`, `xvmctrl.sys`) e representa o jogo na dash. Entre o jogo e o núcleo há DLLs comuns de x64: só o `ntdll.dll` e os drivers dependem da máquina virtual.

Por isso o `xone-era` agora usa, sem alteração, as bibliotecas do próprio pacote no lugar das cópias do Windows e do nosso substituto (`src/era/loader/title_modules.cpp`):

- FH2: `msvcrt`, `msvcr110`, `msvcp110`, `vccorlib110` e `etwplus`, além de `xg_x`. O jogo deixou de depender do pacote Visual C++ 2012 instalado no PC;
- os dois: `kernelx`, sobre o `ntdll` do Windows (`title_kernel.cpp`). Cobre quase tudo o que antes vinha do `kernel32`, inclusive os arquivos; memória, módulos e afinidade continuam nossos;
- Sonic Mania: `msvcrt`, `ucrtbase`, `vcruntime140`, `msvcp140`, `concrt140`, `vccorlib140` e `etwplus`;
- as classes WinRT que o manifesto do jogo declara são servidas pelas DLLs dele, como no console. No FH2, `XboxLiveContext` vem de `Microsoft.Xbox.Services.dll` original e antes era recusada. Conversa por voz e volante são declarados do mesmo modo, mas ainda não foram pedidos nos testes.

O que elas pedem é respondido por `title_module_calls.cpp`: módulos que o Windows não conhece, a versão do sistema do pacote (o `msvcrt` do FH2 só inicia vendo 6.2), linha de comando e pasta temporária do jogo. Um jogo não inicia programas do Windows, não acerta o relógio e não recebe cliente HTTP; o pedido de credencial continua falhando como em um console sem rede. Um nome que falte em uma original é relatado e impede o início; nunca é trocado pela cópia do Windows. A cópia do Windows só é usada quando o pacote não traz a biblioteca.

O `kernelx` original importa só o `ntdll`. O `ntdll` do pacote não serve, porque os números de chamada ao núcleo dele são outros. Recebe de nós as tabelas de idioma que o núcleo do console deixa no processo, e os objetos com nome ficam na sessão do usuário, não na área global do Windows. Ficam com o Windows as funções `Fls*` e de fibers (o Windows novo mudou o formato interno que o original lê) e o tratamento de exceção não capturada (o original trocaria o do processo inteiro). Como no console, `GetDateFormat*`, `GetTimeFormat*` e as funções de console de texto não fazem nada.

As funções de arquivo também são as do original. A proteção das pastas e dos saves fica embaixo delas, nas chamadas ao `ntdll` (`title_files.cpp`): `GAME:\`, `T:\` e `/pasta` viram a pasta do pacote ou do save na tradução do nome, e criar, gravar, renomear, apagar ou mudar um arquivo só é aceito dentro do save, conferido no nome e de novo no arquivo aberto. Links, fluxos alternativos, outros nomes de dispositivo e abertura por identificador são recusados. Um caminho recusado agora dá o erro do original, "caminho não encontrado". `xboxone_era_loader_tests --storage-rules <pacote>/EmbeddedXvd/Windows/System32` repete os testes de proteção sobre o `kernelx` de um jogo; passaram com o do Sonic e o do FH2. No FH2, com save de teste e controle sintético, a versão nova chegou à direção no túnel e ficou equivalente à anterior rodando ao lado (1,56 e 1,38 quadros por segundo, com as duas dividindo a placa e a memória do PC quase no limite). Foi um trecho curto: o menu de pausa abriu nas duas. A abertura pela dash original não foi repetida depois da troca dos arquivos.

Continua nossa a memória do `kernelx`, além de `d3d11_x`, `acphal` e as classes `Windows.Xbox.*`; são do Windows `combase`, `mfplat`, `mfreadwrite`, `ws2_32`, `bcrypt` e o acesso ao áudio, porque as originais chegam a serviços, decodificadores e drivers do console. O próximo passo possível no `kernelx` é a memória, que pede tipos do Xbox que o Windows recusa e é a base da parte gráfica. A parte gráfica original está na seção seguinte.

### Driver gráfico original em 23/12

Por padrão, desde 27/12, o jogo usa os próprios `d3d11_x.dll` e `umd.dll`, sem alteração. Eles produzem os comandos da GPU do Xbox, e `src/graphics/original` os traduz para Direct3D 12; os shaders vêm do DXBC do próprio jogo. É o sucessor aprovado do vínculo anterior, que só atende os pacotes sem esse driver ou com uma revisão ainda não conferida (o log diz qual arquivo) e a opção desligada, `XONE_ERA_ORIGINAL_DRIVER=0`.

A tradução ocupa vários núcleos: uma thread lê os comandos do jogo, outra os traduz (`render_queue.h`) e uma terceira os grava no Direct3D 12 (`command_stream.h`). Grupos de threads traduzem shaders e compilam pipelines antes do primeiro uso, preparam texturas e dados compactados e abrem memória da placa, e três perguntam ao Windows, adiantadas, que memória o jogo escreveu (`write_watch.h`). Texturas dividem blocos de memória da placa e são liberadas após 300 quadros sem uso.

As texturas do Xbox são desembaralhadas por um mapa de blocos 8x8, montado com os endereços da XG original e recusado quando a superfície não segue o padrão; aí vale a cópia da XG. No teste contra a XG original, os bytes foram iguais nos dois sentidos e o tempo caiu de 1.105 para 127 ms, já com a montagem dos mapas. O aplicativo pede ao Windows o relógio de 1 ms: sem isso, um `Sleep(1)` do jogo levava 15 ms.

Na RTX 4070, FH2 em corridas de piloto automático de 24/12, com o perfilador ligado e o jogo limitado a 30 FPS. Os valores são por janela de 5 s:

| | Antes | Depois |
|---|---:|---:|
| Chegada à estrada (FPS) | 19,2 | 27,8 |
| Pior quadro da chegada (ms) | 445 | 196 |
| Direção (FPS) | 25,0 a 29,3 | 27,5 a 29,7 |
| Pior quadro ao dirigir (ms) | 46 a 161 | 62 a 173 |

É uma corrida de cada lado, com trajetos diferentes: na última o carro não parou no muro. A média subiu, mas ainda há engasgos isolados de 97 a 173 ms ao dirigir; no de 135 ms o tradutor ficou ocioso quase todo o tempo, esperando o jogo. O driver da NVIDIA pode pausar cerca de 0,5 s ao compilar certos shaders pela primeira vez.

Defeitos visuais corrigidos no FH2, conferidos em capturas da mesma estrada contra o vínculo atual: serrilhado (os programas do jogo leem HTILE, FMASK e stencil para suavizar bordas, e a tradução não os fornecia; faltava também alpha to coverage) e ausência das sombras do sol (os amostradores de comparação eram criados como comuns quando o jogo entrega o shader sem a lista de recursos; um mapa de sombra que reaproveita memória de textura também não era limpo). Sonic Mania, com save novo nos dois caminhos, mostra as mesmas cenas e cores do vínculo atual, dos logotipos à abertura em Angel Island. Não foram testados outros jogos nem uma sessão longa.

Em 24/12 foram corrigidos dois defeitos achados pelo mantenedor no FH2:

- **O jogo fechava sozinho.** Uma textura BC5 antiga ficava registrada no endereço que o jogo já usava para outra, RGBA8; a cópia entre as duas era inválida e o Direct3D 12 removia a placa. A busca por endereço agora só aceita a textura que combina em formato e tamanho.
- **Desfoque quebrado.** Só as 64 linhas do topo recebiam o desfoque de movimento, com um corte reto. O `umd.dll` pede ao sistema uma janela para os 32 MiB de ESRAM (pedido `0x198`, tipo `0x80000002`), e a resposta era memória comum. Os programas do jogo liam ali o HTILE vazio e perdiam profundidade e stencil no resto da tela. A janela agora mostra a ESRAM real, a mesma que o jogo mapeia. O tradutor usa um endereço só para cada pedaço dela, e a placa a acessa diretamente. O HTILE e o FMASK são escritos na ordem dos comandos da GPU. Na estrada, o desfoque ficou contínuo, com o carro nítido, e a fumaça passou a se misturar com a cena.

Com as duas correções, e antes das de 25/12, uma corrida na mesma estrada ficou entre 28,6 e 30 FPS por janela de 5 s, com três quadros isolados de 93 a 192 ms. Duas rodadas de 100 s com cópias do save que fechava foram até o fim, no mapa do festival; dirigir a partir desse save não foi testado.

Em 25/12 foram corrigidas três causas dos engasgos, todas no runtime e sem nada específico do FH2:

- **Saves.** Cada gravação relia a pasta e conferia todos os outros contêineres na thread do jogo. Agora a thread de saves os lê quando o jogo abre o espaço, e o caminho completo é conferido uma vez por contêiner. O primeiro save da sessão no FH2 caiu de 991 para 3 ms; os feitos ao dirigir levam de 3 a 5 ms.
- **Memória.** Abrir memória para a placa e devolvê-la, o que pode esperar a GPU, mantinha presa a trava de toda a memória do jogo. Isso agora ocorre fora dela. No teste, enquanto uma devolução leva 57 ms, outra thread espera 2 ms.
- **Alocações.** Cada pedido de memória gráfica consultava um arquivo no disco. A resposta agora fica guardada.

No mesmo trajeto, nos cerca de 27 s até o carro parar no muro, os quadros acima de 48 ms passaram de vários, com piores de 158, 148 e 93 ms, para um de 51 ms, com 29,8 a 30 FPS por janela de 5 s. Em 27/12 as pausas do carregamento da abertura caíram de até 0,85 s para até 0,37 s, e a da entrada na cena da estrada, de 0,68 a 0,80 s para 0,44 s; ao dirigir, 60 s ficaram a 30 FPS, com pior quadro de 38 ms fora um de 75 ms. É uma corrida de cada lado; a de antes usou um perfilador mais pesado.

Também em 27/12, com o driver original: uma sessão de 10 minutos do FH2 terminou com memória estável (9,4 GiB, sem crescer a partir do minuto 7) e som sem nenhuma interrupção, com 40 ms de atraso constante; na tela de título, o ciclo de 117 s e a imagem conferem com os de outra implementação independente do mesmo jogo, com diferença média de cerca de 1 em 255 nos quadros de mesma câmera. O Sonic Mania ficou a 60 FPS nas telas, com quadros de 100 a 160 ms apenas onde o próprio jogo demorou a entregá-los. Quando outro programa pesado usa a placa de vídeo, o FH2 cai para cerca de 20 FPS e a entrada na cena chega a 0,6 s; ele voltou a 30 FPS assim que a placa foi liberada. O piloto automático para no muro: corrida completa, trânsito, chuva e comparação com um console real seguem sem teste.

As correções gráficas estão na tradução e valem para os futuros modos Fiel e Enhanced, que ainda não existem como opção. A abertura do FH2 é um vídeo Bink (`IE_opening.bk2`): as manchas de compressão na fumaça aparecem nos dois caminhos, e a imagem dupla na troca de cena é a transição do próprio vídeo.

Quando a placa é perdida, o log diz a causa. `XONE_ERA_D3D12_DEBUG=2` acrescenta os últimos comandos da GPU, e `=1` liga também a validação do Direct3D 12.

Ainda não traduzidos, e informados no log quando um jogo os pede: stream output, segundo plano de vídeo, fila de compute, a opção `0x400000` da swapchain e parte das cópias do motor de cópia (LZ e janelas em blocos). Superfícies que a GPU desenhou voltam para a memória do jogo quando ele as lê: as lineares ao fim de cada lote, as em blocos quando a mesma memória é usada de outra forma; profundidade e MSAA não voltam.

`xboxone_era_loader_tests --original-driver <pacote>/EmbeddedXvd/Windows/System32` desenha uma cena pelo driver do pacote e confere os pixels e a memória, inclusive a ESRAM vista pelo jogo e pelo driver. Exige a placa de vídeo e um pacote com o driver 6.2.11295.

### Constantes, Flush e PIX no FH2

Na RTX 4070 com XG 11295, o produtor compara constantes de até 512 bytes depois da leitura canônica e só reutiliza um CBV com conteúdo idêntico, mesmo tamanho, mesma arena e bloco ainda vivo. A reserva continua integral. O Flush imediato legado envia a drenagem e a sinalização à fila sem aguardar a resposta do worker. Esperas explícitas e escritas de labels continuam síncronas no produtor.

Em `.local/structural-20261213`, `compare.py` usou cópias do mesmo save e entrada sintética. Janelas completas na saída do túnel com foco, sem captura, pipeline abaixo de 3 ms por quadro e sem compilador detectado no trecho. Houve builds externos em outros momentos. Cada coluna cobre cerca de 5,25 s. São intervalos de apresentação, sem aferição da velocidade da simulação.

| Por quadro, salvo FPS | controlRoad · 074f6a5 · 5651–5661 | newRoad · 2a7cec34 (prefixo SHA-256 do exe) · 5624–5637 |
|---|---:|---:|
| FPS | 2,091 | 2,674 |
| Draws | 4.831,2 | 4.831,0 |
| Uploads de constantes | 15.496 | 11.537 |
| Captura de constantes (ms) | 32,55 | 26,67 |
| Espera por respostas (ms) | 154,42 | 119,17 |
| Espera em barreiras (ms) | 40,30 | 1,63 |
| Submissões | 87,0 | 89,9 |
| READBACK de buffers (bytes) | 15.527.796 | 15.527.796 |

O candidato evitou 4.085 escritas no heap de upload por quadro, 1,21 MB com alinhamento. Os 33 READBACKs saíram de UAVs. Outros 8.400.488 bytes passaram pelo transporte GPU em ambos. O SRV de 62.128.404 bytes teve upload integral aos 179,35 s. O trecho de direção teve 3,79 reutilizações de buffers ≥32 MiB por quadro, sem upload integral ou parcial nessa classe. Uso local de 5.170/11.242 MiB ao fim da janela. Os contadores agregados não provam residência por recurso.

O HUD mostrou 124 e 123 na entrada do trecho, com iluminação diferente. Uma amostra curta por versão não estabelece ganho sustentado nem equivalência visual. O teste de agrupar eventos encontrou zero oportunidades e saiu do código. O executável final 6c1a08ba chegou ao túnel, perdeu foco e não forneceu outro par válido.

O PIX local `drive-timing.wpix` do candidato registrou 22.572 amostras de CPU em 54 threads e trabalho de GPU com duração na fila 9, sem perdas ETW. Intervalo confiável de 1.343 a 5.143 ms. Houve compilação externa durante o PIX. Usar para diagnóstico. O teste isolado do [CFencePool MIT](https://github.com/microsoft/D3D12TranslationLayer/blob/637158945a99b6de0b562f75700a7fc1ac58a720/include/ImmediateContext.hpp#L19-L99) mostrou que a consulta pela cabeça da fila com um valor de conclusão exige separar as linhas de tempo de fences independentes. O pool ERA mantém a fence de cada entrada. Nenhum código Microsoft incorporado.

### Direção e revisão do renderer em 13/12

Em `6e80e19`, o quadro 5648 aos 345,33 s mostrou o Huracán no túnel, HUD a 132, traçado e objetivo. A janela perdeu foco entre 355,22 e 360,62 s. Aos 380,46 s já aparecia o menu. Em `.local/structural-20261213`, `python window.py road4 346 355.218` dá 2,029 FPS em 18 intervalos após a captura. Uma janela completa de 11 quadros teve 4.739 draws por quadro, 160 ms de espera por respostas, 43 ms em barreiras, 42 ms em escrita de labels e 107 ms de ingresso de recursos. Os tempos se sobrepõem. Houve 34 cópias para heaps READBACK, 23.916.404 bytes por quadro. Não há PIX desse recorte, confirmação de velocidade original ou comparação suficiente para atribuir ganho. As médias históricas de menu não servem de baseline de direção.

Reanálise de `road4` em `6e80e19` — 8,871252 s acumulados nos 18 intervalos, P50/P95/P99 de 495,909/541,043/541,043 ms pelo posto mais próximo. Nos 11 quadros completos, os 41,617 ms de labels, 43,018 de barreiras e 13,091 de limpeza já integram os 160,130 ms de respostas por quadro. A contagem de READBACK mede cópias gravadas, sem demonstrar consumo pela CPU.

Em `df42a52`, a escrita imediata legacy elegível deixa de aguardar a resposta do worker. A fence e a publicação ordenada continuam obrigatórias. A espera pode migrar para o próximo consumidor. O ganho líquido e a possibilidade de reutilizar uma cópia ainda válida permanecem em aberto.

Com `XONE_ERA_TRACE_DEPENDENCIES=1`, cada categoria registra até 4.096 observações. Respostas, labels e esperas por fence de memória têm limiar de 1 ms. `mirror` identifica publicação de buffer e motivo, inclusive escrita e alias. Os instantes em ns são observações do host. A conclusão pode anteceder o despertar da thread. Não somar esses tempos nem usá-los como execução da GPU.

Diagnóstico Windows x64/Release em `df42a52` com instrumentação até `aa5484a`, saves isolados e builds externos concorrentes. Nenhum par válido com `87b12e8`. No FH2 o comando de direção começou aos 296,568 s e 211,037 s em tentativas distintas. A primeira ainda mostrava a introdução aos 345 s. Na segunda, oito capturas de 276,260 a 459,023 s tinham todos os pixels RGB (1, 0, 1), mesmo com o contador nonblack cheio. Sem confirmação de HUD, movimento ou velocidade. O áudio abriu em estéreo a 48 kHz. Green Hill e HUD apareceram no controle Sonic Mania.

Com `XONE_ERA_TRACE_AFTER_MS=320000` a partir da primeira sonda, a segunda sessão começou a registrar aos 327,495 s. Antes do truncamento, entre 339,740 e 344,953 s, 165 respostas longas de barreira sem sobreposição na mesma thread acumularam 766,105 ms até o início no worker, 15,615 ms dentro dele e 2,602 ms até o retorno observado. A janela sem foco e com imagem uniforme serve apenas para diagnosticar a fila. As 552 cópias para READBACK (252.666.240 bytes) coincidiram com 216 publicações de buffers, 48 por leitura e 168 por escrita. As gerações podem atravessar janelas. Não inferir cópias descartáveis por subtração. Repetir em direção focada sem builds, ligando cada geração ao primeiro consumidor antes de alterar barreiras.

O relógio pertence à swap chain. Uma amostra de imagem só exige transferência síncrona no quadro solicitado. O cache de PSOs possui as tarefas de compilação e seus dados. O cache de descritores compartilha tabelas pelo identificador dos samplers. A memória ERA controla a reutilização por dispositivo, chave de alocação e fence. A fila de submissões mantém os recursos até a conclusão da GPU. O caminho de texturas agrupa leituras de linhas contíguas sem ler os intervalos de preenchimento.

A [DDI do D3D11On12](https://github.com/microsoft/D3D11On12) separa o adaptador de comandos e o contexto de execução. O [gerenciador de estados da TranslationLayer](https://github.com/microsoft/D3D12TranslationLayer/blob/master/include/ResourceState.hpp) é uma referência MIT para transições e esperas. Integrá-lo diretamente exigiria conciliar a identidade de cada subrecurso com as páginas DDR/ESRAM e as gerações de aliases do KernelX. Nenhum código externo incorporado. Manter uma fila e uma autoridade de memória.

### Propriedade e dependências

| Área | Responsabilidade e limite |
| --- | --- |
| Conteúdo, SystemOS e UI | Catálogo e inspeção identificam originais. AppModel e bootstrap ficam separados da execução ERA. A dash original usa o supervisor compartilhado. |
| ERA | Loader e TLS mantêm a imagem AMD64. A sessão liga serviços, input e storage. O worker opcional de armazenamento conserva a ordem das gravações. O worker ACP processa áudio e o host fornece a saída. |
| Memória | O kernel ainda concentra backing, proteção CPU, guards de DDR e aliases de ESRAM. O contrato em `era/memory` liga as reservas do produtor às submissões. A imagem nativa só pode ser reutilizada enquanto a geração e a residência continuarem válidas. |
| Gráficos | O device possui o stream, o worker, a fila D3D12 e o pool de compilação. O contexto mantém bindings e o lote aberto. Os blocos de upload, descritores e PSOs continuam vivos pela submissão até a fence. A publicação de labels respeita a ordem da fila mesmo com callbacks fora de ordem. |
| Separação restante | `graphics/device/era_d3d11x.cpp` ainda implementa vtables, draw, dispatch, recursos e parte de Present. XG agora recebe o layout e a dimensão da textura. Não depende do objeto privado de textura. O backend de memória de vídeo ainda cruza o kernel. |

A referência para separar registro e execução é [BatchedContext](https://github.com/microsoft/D3D12TranslationLayer/blob/master/include/BatchedContext.hpp) com [D3D11On12](https://github.com/microsoft/D3D11On12). O [stream do DXVK](https://github.com/doitsujin/dxvk/blob/master/src/dxvk/dxvk_cs.cpp) serve para comparar espera por sequência. [D3D12MA](https://github.com/GPUOpen-LibrariesAndSDKs/D3D12MemoryAllocator) pode administrar heaps do host, mas não cobre os contratos de alias do título. Manter a disciplina de validação por título do [x360-native](https://github.com/fabegalo/x360-native). Nenhuma dependência nova. [WinDurango](https://github.com/WinDurango/WinDurango) e [xvalkyrie](https://github.com/sammwyy/xvalkyrie) foram consultados sem incorporar código.

### Medição do FH2

Windows x64 Release, RTX 4070, FH2 1.0.0.64, XG 11295, saída estéreo 48 kHz e decodificação XMA2 verificada nos logs. Usar storage vazio isolado por execução, `--stop-on-missing-imports`, timing 1, A a cada 1.500 ms e evento de direção a partir de 290 s com uma janela de pelo menos 2.500 draws por quadro. Medir apenas janelas completas com essa carga após o início da entrada sintética e até 380 s. O 1% low usa a média dos piores ⌈N/100⌉ intervalos de Present. Os tempos inclusivos se sobrepõem.

No baseline `c412cf3`, o upload integral de um SRV de 62.128.404 bytes custou 188,945 ms aos 187,55 s. A amostra lenta ocorreu antes da entrada sintética. Durante o recorte, a espera por respostas do worker inclui a fila anterior. Os contadores históricos somam retornos para o backing e para heaps READBACK. O campo `staged_bytes` separa a segunda parcela. Nenhum desses contadores mede a leitura efetiva pela CPU.

[PIX Timing](https://learn.microsoft.com/windows/pix) registrou 1,825 s após a janela do baseline, com 23.124 amostras de CPU no sistema e zero eventos ETW perdidos. A trilha GPU veio vazia. O controle de apresentação passou em 109 verificações. Com [RenderDoc](https://github.com/baldurk/renderdoc) e [Nsight Graphics](https://developer.nvidia.com/nsight-graphics) surgiram divergências de pixels nesse controle e o Nsight expirou ao conectar. Repetir o perfil GPU com a instrumentação desde o lançamento e conferir a imagem sem instrumentação.

### Resultados das sessões supervisionadas

Uma execução por revisão, com o código de `c412cf3` e `512fdd1`. O envio de comandos pelo controle sintético começou aos 294,29 e 293,26 s. Os logs e os scripts de cálculo estão em `.local/structural-20261213` na máquina de teste. Rodar `python stats.py baseline candidate` e `python matched.py baseline candidate` nessa pasta.

| Janelas completas com entrada sintética | Intervalos de Present | FPS | 1% low |
| --- | ---: | ---: | ---: |
| Referência até 380 s | 131 | 1,584 | 1,041 |
| Modular até 380 s | 150 | 1,817 | 1,264 |
| Referência entre 296 e 337 s, carga filtrada | 17 | 1,655 | 1,331 |
| Modular entre 296 e 337 s, carga filtrada | 51 | 1,903 | 1,558 |

O filtro exige 5.000 a 5.500 draws e menos de 10 ms de pipeline por quadro. Houve compilação externa durante parte da segunda sessão. A amostragem de processos a cada dois segundos não detectou compilador no recorte filtrado. Não há monitoramento equivalente da referência. As amostras são pequenas, com trajetórias, residência e aquecimento dos caches potencialmente diferentes. O 1% low dos recortes representa só o pior intervalo. O evento confirma a injeção de entrada. A presença de controle efetivo pelo jogador segue sem comprovação. A diferença observada não estabelece causalidade.

No recorte filtrado, produtor e worker passaram de 472 e 418 ms para 404 e 359 ms por quadro. A espera por respostas caiu de 239 para 197 ms. Escritas e barreiras passaram de 61,5 e 60,2 para 47,2 e 37,3 ms, enquanto clears subiram de 28 para 45 ms. O lock de ingresso de texturas custou 3,4 ms na segunda execução. Houve 34 cópias para READBACK por quadro, totalizando 23.916.404 bytes por quadro. A média de imagens ESRAM pendentes variou de 19,65 para 88,16. Duas cargas integrais de 62.128.404 bytes no mesmo endereço custaram 89 e 95 ms antes da direção. A identidade do conteúdo não foi verificada.

Nos mesmos 51 intervalos, foram 5.337 draws e 95,8 submissões de lotes de desenho por quadro. A parcela `fence_wait` foi de 0,11 ms. Ela mede o intervalo entre os marcadores de envio e conclusão no caminho de draw, sem incluir as esperas em outras etapas. As 17.308 cópias de constantes registradas por quadro merecem investigação separada dos uploads integrais. O cache de entradas de buffer teve 3.829 acertos por quadro. Comparar 17,66 MB por quadro custou 1,53 ms. As cópias integrais de buffers passaram de 32,65 para 66,27 por quadro, com o volume caindo de 5,34 para 3,63 MB. A contagem isolada é insuficiente para concluir que houve invalidação excessiva.

Priorizar a relação entre cada espera, a sequência do lote, a fence e o primeiro consumidor CPU. Verificar a geração dos aliases antes de reutilizar cópias. Falta isolar o custo do diagnóstico com timing desligado e medir invalidações e sincronização por draw. A captura PIX ainda não permite separar execução GPU da espera na fila. O primeiro alvo de 5 FPS continua aberto.

Sonic Mania apresentou 4.130 intervalos entre 10 e 80 s, média de 59,00 FPS. A captura de 1920 × 1080 mostra Green Hill, personagens e HUD. Faltam comparação visual com referência, validação manual dos controles, sincronismo audiovisual e velocidade da simulação.

O build da Área de Trabalho passou em oito testes focados, no roundtrip CPU e nos metadados gráficos com XG original. Em sessão visual separada de 375 s, o FH2 recebeu entrada sintética aos 293,95 s. A imagem aos 313,89 s mostra o carro na cidade em tomada cinematográfica. Aos 374,39 s aparece o menu Início sobre a cena. As capturas alteram a sincronização e ficaram fora da comparação. Tratar as médias como taxa de apresentação sob carga. Para medir direção jogável, delimitar o trecho por HUD e resposta à entrada, excluindo transições e menus. A correção dos efeitos e objetos ausentes continua em aberto.

## 2026-11-07 — AppModel e ponte gráfica: contratos independentes de originais

- AppModel observa saída normal sem handshake obrigatório; `appmodel_lifecycle owned_fixture` mantém o protocolo de teste explícito. Preservadas as verificações de registro, pacote/AUMID, caminho e hash, sem fallback Win32. JSON distingue identidade de ativação e lifecycle da fixture; timeout normal não encerra o processo do broker.
- `FramePipe` Windows desktop conecta um produtor identificado ao `Presenter` existente por pipe local, com pixels RGBA/BGRA, padding, sequência, limite de 64 MiB, confirmação de recebimento e I/O cancelável. Frames recebidos permanecem externos, sem certificação SystemOS. Transporte GPU compartilhado e integração automática AppModel→ponte continuam pendentes.
- Build nova Windows x64/MSVC Release e dez grupos CTest afetados aprovados; um caso AppModel de symlink ignorado por falta de privilégio. Evidência, uso e limites em [M1-STATUS.md](docs/M1-STATUS.md). Nenhum deployment no host, original executado, frame Xbox ou ganho de desempenho demonstrado.

## 2026-11-07 — Gaming Services: contexto correto e recusa real do XVD

- Resolvida a falha de carregamento `xsapi.dll`: sua regra de execução é condicionada à identidade Gaming Services. O comando Microsoft `Invoke-CommandInDesktopPackage` permite carregar o provedor instalado sem mudar ACL, políticas ou registro de pacotes. Token administrativo sozinho não bastava.
- Ferramentas opt-in `xboxone_xvd_mount_probe` e `tools/probe_xvd_readonly.ps1`: diagnóstico sem montagem por padrão; montagem somente leitura exige opção explícita e sessão elevada. Confere identidade/assinatura do provedor, usa `Q:` apenas se livre e registra abertura, montagem, desmontagem e remoção do volume. Nenhum código do XVD é executado.
- Provedor instalado carregou e abriu adaptador com `S_OK`/handle válido. **As tentativas reais com `system.xvd` do OSU1 e OSU2 retornaram `0x80070570` na montagem**, sem volume remanescente. A causa dessa recusa não foi determinada; o código não comprova corrupção do ZIP ou incapacidade universal do formato. OSU3 não foi repetido por compartilhar o SystemOS verificado do OSU2.
- Build Windows x64/MSVC Release e `xvd_probe_safety` aprovados (quatro casos, sem montagem/deployment); script analisado e caminhos reais de diagnóstico/falha exercitados. Montagem bem-sucedida/timeout de montagem permanecem não demonstrados; nenhuma CI nova, execução SystemOS ou imagem autêntica. Evidência/comando manual: [M1-STATUS.md](docs/M1-STATUS.md).

## 2026-11-07 — contrato de carregamento nativo: TLS estático

- `inspect` e `xboxone-systemos prepare` agora validam o diretório TLS PE32+ e expõem template, índice, zero-fill, alinhamento e callbacks ordenados. Endereços fora da imagem, índice sem armazenamento gravável, callbacks sem código executável, tabelas truncadas e limites excedidos são recusados antes do lançamento. Mantidos os limites de metadados por perfil.
- Fixture própria, sem CRT, passou pelo CLI de produção: inicialização TLS/callback antes da entrada, dados independentes em duas threads, callbacks de criação/encerramento e reinicialização em dois processos. O Windows continua responsável pelo loader; nenhum loader PE alternativo ou API Xbox fictícia foi introduzido.
- Windows x64/MSVC Release: **10 grupos CTest afetados aprovados**, incluindo 21 testes Python de PE/grafo e 10 de CLI. Symlinks locais continuam indisponíveis por privilégio; CI nova/outros hosts não executados. Evidência e limites: [M1-STATUS.md](docs/M1-STATUS.md).
- Após solicitação explícita do mantenedor, os ZIPs foram extraídos em pastas separadas `build-osu/OSU1`, `build-osu/OSU2` e `build-osu/OSU3`, ignoradas pelo Git: 62 XVDs, 10443231232 bytes, CRC e SHA-256 dos membros conferidos contra o catálogo anterior. ZIPs em Downloads preservados; não foram refeitos seus hashes integrais. OSU2/3 permanecem conjuntos históricos One; componentes One/Series do OSU1 não são misturados entre perfis. Nenhum conteúdo interno descriptografado, componente executado, pacote registrado ou frame autêntico produzido. **Dashboard e jogos continuam sem execução demonstrada**.

## 2026-11-07 — base de I/O: caminhos longos sem mover conteúdo

- Corrigida falha reproduzida do inventário Windows em caminho de 336 caracteres. Inspeção, fingerprint, manifesto de sessão e leitura Appx compartilham a conversão interna para caminhos estendidos; preservados hashes, limites, isolamento e inspeção dos ancestrais antes de normalizar `link/..`.
- Fixtures próprias validam leitura/inventário/preparação com diretórios Unicode acima de 380 caracteres, aliases ordinário/estendido do mesmo arquivo e hashes inválidos. Lançamento nativo de executável com caminho total acima de 260 caracteres passou quando o diretório de trabalho é aceito pelo Windows. Diretório de trabalho muito longo continua recusado por `CreateProcessW` neste host (`267`), agora com diagnóstico específico e sem mudança silenciosa de pasta.
- Build Windows x64/MSVC Release (`/O2 /Ob2 /DNDEBUG`) e **10 grupos CTest afetados aprovados**. Cobertura de symlinks/reparse points não pôde ser exercitada por falta de privilégio local; CI desta alteração e outros hosts não executados. Detalhes: [M1-STATUS.md](docs/M1-STATUS.md).
- Trabalho gráfico preexistente preservado. Nenhum original modificado, pacote registrado, ganho de FPS medido ou componente Xbox executado. Dashboard e jogos continuam dependentes de insumos originais legíveis e dos contratos de runtime ainda ausentes.

## 2026-11-05 — M1.2: contratos AppModel e backend de ativação Windows

- `xboxone_systemos` distingue Win32 e AppModel. Leitura de `AppxManifest.xml` pelo Windows SDK, snapshot <=1 MiB conferido por SHA-256, XML sem DTD/resolver externo; identidade, Application ID, EntryPoint/AUMID, dependências e capacidades entram no grafo com revisão/procedência. Bindings explícitos; ambiguidades, versões, caminhos e contratos desconhecidos bloqueiam execução.
- Backend `IApplicationActivationManager` integrado sem fallback para `CreateProcessW`. Registra HRESULT/resultados Win32, identidade/caminho do PID e eventos do protocolo próprio de início/encerramento. Fixture empacotada desktop própria compilada, sem janela/renderizador; **não é prova de UWP, WinRT de Xbox ou SystemOS**.
- Windows x64/MSVC: **sete grupos focados aprovados**; AppModel tem 28 verificações de caminho e 16 testes Python (um caso de symlink ignorado por falta de privilégio local). Mantidas as regressões de bootstrap/grafo. API real, fora da restrição de COM: criação do ativador `S_OK`, permissão de foreground `0x80070005`, `ActivateApplication` de AUMID inexistente `0x80073CF1`. Isso comprova uma falha real, não ativação bem-sucedida.
- **Entrega parcial quanto à execução:** Windows Sandbox indisponível neste host; o runner descartável recusou registro na instalação do usuário (`registration_attempted=false`). O executável próprio chegou pelo bootstrap à falha real de pacote não registrado. Ciclo de vida positivo/segundo modelo de execução continuam **não demonstrados**; dependências de pacote em execução, classes WinRT/UWP e componentes originais continuam bloqueados. Evidência/comandos: [M1-STATUS.md](docs/M1-STATUS.md).
- **CI do código aprovada:** [run 41964198051](https://github.com/fabegalo/xboxone-native/actions/runs/41964198051), commit `fb1dbaf`: Windows **12/12**, Linux **8/8**, macOS **8/8**. Cobertura de symlinks obrigatória; testes AppModel Windows separados e sem deployment. Alterações gráficas concorrentes preservadas fora do commit.

## 2026-11-05 — M1.1: CI e grafo estático de dependências PE

- Corrigida a validação Windows: preservar `link/..` antes da inspeção de cada ancestral, tanto no inventário quanto no fingerprint. Caminhos relativos com raiz ambígua são recusados. Fixtures do bootstrap usam a raiz temporária canonicalizada; entradas reais continuam recusando symlinks/reparse points. A CI exige cobertura de symlinks, sem transformar falta de privilégio em aprovação.
- `xboxone_inspection`: imports normais e delay-load (RVA/VA legado), nomes/ordinais distintos, exports/aliases/ordinais esparsos e forwarders. Identifica API Sets sem deduzir host/schema; expõe bytes de RT_MANIFEST/RT_VERSION e presença dos diretórios CLR/TLS. Limites de RVA, seções, tabelas, strings e recursos são validados.
- `xboxone_systemos prepare`: JSON determinístico com nós por artefato/revisão/SHA-256/procedência e arestas por símbolo, incluindo encaminhamentos transitivos, ciclos e falhas precisas. Provedores exigem bindings explícitos e identidade validada; exports encontrados **não autorizam execução privada, delay-load, API Set ou ativação SxS/WinRT**.
- Windows x64/MSVC Release: **oito grupos afetados aprovados**, incluindo **16 testes Python novos de PE/grafo**, 103 verificações estruturais, 19 nativas e 7 testes CLI do bootstrap. Este host não permite criar symlinks; a validação efetiva desses casos depende dos runners com cobertura obrigatória. **CI aprovada nos três sistemas** no run [41960184838](https://github.com/fabegalo/xboxone-native/actions/runs/41960184838), commit `4b336b5`: Windows 9/9, Linux 7/7, macOS 7/7; cobertura de symlinks obrigatória, sem casos ignorados.
- Busca limitada aos insumos fornecidos: o diretório ZIP do **OSU2**, consultado somente para leitura, contém os oito XVDs já catalogados e nenhum PE/manifesto diretamente legível. Tamanho/lista coincidem com o catálogo anterior; hashes completos não foram recalculados nem certificados novamente. Permanece o bloqueio por conteúdo interno criptografado já documentado. Nenhum OSU alterado/extraído, componente original executado ou frame autêntico produzido.
- A camada gráfica e as alterações concorrentes foram preservadas fora deste commit. Detalhes e limites: [docs/M1-STATUS.md](docs/M1-STATUS.md). Nenhuma Release publicada.

## 2026-11-04 — M1: sessão versionada e execução nativa sintética verificável

- **M0 publicado na `main`: `7307692`.** Preservados OSU1/2/3, perfis, hashes e originais. OSU2 é a referência histórica inicial de investigação; OSU3 compartilha seu SystemOS, mas continua pacote independente. Versão comercial da dashboard não confirmada; revisão bruta `0x341400004723ad20` não foi promovida a versão autenticada.
- Biblioteca independente `xboxone_systemos` e CLI `xboxone-systemos prepare|run`: manifesto por revisão, SHA-256/procedência por artefato, dependências explícitas sem fallback e diagnóstico de serviços ausentes. PE de kernel, DLL como entrada, CLR, imports atrasados/privados e contratos não auditados bloqueiam execução.
- Backend Windows AMD64 usa o loader real (`CreateProcessW`), confere exports kernel32 explicitamente autorizados e supervisiona um processo por Job Object, com prazo e limpeza após timeout. Memória, imports e threads foram exercitados por **código sintético próprio**, sem renderer ou código Xbox.
- **Build Release Windows x64/MSVC 19.44.35229 aprovado; sete grupos focados passaram**, incluindo inspeção/inventário, ZIP/pré-checagem e os três grupos de bootstrap. Na última revisão do bootstrap: **103 verificações estruturais, 19 nativas e 7 testes Python de CLI**, incluindo falha do loader, saída 27, timeout sem filho vivo, Unicode, hashes e versões divergentes. Symlinks/junction foram pulados por falta de privilégio. Linux/macOS/ARM64 não executados.
- Evidência local: `build-m1/m1-bootstrap-evidence.json` registra PID real, retomada da thread, `stage=exited`, `exit_code=0`, origem sintética e **zero frames autênticos**. O componente verificou memória/proteção e uma thread real. Nenhum executável original SystemOS estava legível; não houve tentativa de executar conteúdo criptografado ou alegação de dashboard inicializada.
- Contrato de entrega ao backend gráfico paralelo, limitações e dependências: [docs/M1-STATUS.md](docs/M1-STATUS.md). Código gráfico concorrente preservado. Próxima etapa: [docs/NEXT-TASK.md](docs/NEXT-TASK.md). Nenhuma Release publicada.

## 2026-11-04 — Camada `Presentation` C++20 (Win32 + Direct3D 12) e contrato de saída gráfica

- Removida em 2026-12-22 com o dashboard recriado. Biblioteca `xboxone_presentation` (`include/xboxone_native/presentation.h`, `src/presentation.cpp`, `src/presentation_d3d12.cpp`) implementada em C++20 para Windows x64, sem dependências externas além do Windows SDK (`user32`, `d3d12`, `dxgi`, `dxguid`).
- Ciclo de vida completo: criação/destruição de janela Win32, bomba de mensagens não bloqueante, seleção de adaptador Direct3D 12 (hardware com fallback opcional para WARP), fila de comandos, alocadores por frame, sincronização por `ID3D12Fence`, `IDXGISwapChain3` (`DXGI_SWAP_EFFECT_FLIP_DISCARD`), `ResizeBuffers`, reconstrução de swapchain (`recover_swapchain`) e upload de buffers externos (`rgba8_unorm` e `bgra8_unorm`, com `row_pitch_bytes` compacto ou alinhado) sem realocação por frame em regime estável.
- Isolamento de proveniência (`FrameOrigin::synthetic_test`, `external_host_buffer`, `systemos_component`): quadros sintéticos e buffers externos prefixam a janela com `[SYNTHETIC TEST - NOT SYSTEMOS]` e mantêm `authentic_systemos_frames = 0`. A origem `systemos_component` e o descritor `SystemOsSurfaceHandoffDesc` exigem SHA-256 hexadecimal de 64 caracteres e revisão bruta não nula.
- Interfaces `BackendKind::vulkan` e `BackendKind::metal` preparadas na mesma fachada C++20; retornam erro explícito de backend ainda não implementado, sem stubs de sucesso falso.
- Validação focada no Windows x64 (`MSVC 19.44.35207`, GPU `NVIDIA GeForce RTX 4070` e validação adicional em `WARP`): `ctest --test-dir build-checked -R "^presentation_regressions$" --output-on-failure` aprovou **109 verificações** (inicialização, apresentação sintética com readback real da backbuffer na GPU, conversão `BGRA8 -> RGBA8`, `row_pitch_bytes` com padding, múltiplos resizes, rejeição e recuperação de erros, fechamento de janela e reinicialização). **Nenhum componente original do SystemOS foi executado; o teste é estritamente sintético.**

## 2026-11-04 — M0 retomado: OSUs separados por alvo e pré-checagem SystemOS

- **Manter OSU1, OSU2 e OSU3.** OSU1 contém candidatos Xbox One e componentes Scarlett; OSU2/OSU3 são bases históricas do Xbox One original. Nenhum ZIP fornecido foi identificado como exclusivamente de outro console. `ScarlettHost.xvd` foi excluído da seleção SystemOS/One, sem apagar ou reempacotar o OSU1. A classificação usa o papel OSU registrado e o layout observado, não autenticação Microsoft.
- `tools/systemos_preflight.py` implementado: verifica novamente o SHA-256 do ZIP, compara prefixos nativos e metadados com o estudo completo anterior e cria um perfil isolado por arquivo. Não usa o nome atual do ZIP como identidade nem busca componentes em outro pacote. Hashes completos dos membros são reutilizados do estudo anterior, vinculados ao hash verificado do ZIP; não foram recalculados nesta rodada.
- Aplicação real aos três insumos: 37 candidatos SystemOS/recursos no OSU1 e 2 em cada OSU legado, sem divergência de revisão nos conjuntos selecionados. HostOS/templates permanecem como referências; ERA, firmware, atualizador, utilitários de desenvolvimento e Scarlett não são tratados como executáveis do shell. `uERA.xvd` tem revisão própria e não foi misturado ao SystemOS.
- Os 62 XVDs continuam com o bit de desativação de criptografia ausente. Nenhum PE interno foi obtido. As atualizações também não contêm volumes inicializados `settings-saved.xvd`/`user.xvd`; isso é ausência de estado de console, não prova de defeito no OSU. Não foram criados volumes vazios.
- **9 testes novos de pré-checagem passaram** no Windows x64, com fixtures sintéticas: identidade por hash, renomeação, alteração de ZIP, adulteração de referência, catálogo inválido, revisão misturada, flag sem criptografia e exclusão de Scarlett/ERA. Pacote desconhecido recebe classificação indeterminada, não uma afirmação de ausência de conteúdo One. O novo teste está registrado no CTest; as suítes anteriores não foram repetidas. Não houve alteração C++ nesta retomada nem execução de componentes originais.
- Detalhes, classificação para limpeza e comandos: [docs/M0-STATUS.md](docs/M0-STATUS.md). Próximo trabalho: [docs/NEXT-TASK.md](docs/NEXT-TASK.md). READMEs, AGENTS, CLAUDE e documentos de pesquisa existentes permaneceram inalterados nesta retomada.

## 2026-11-04 — incremento local de inventário e estudo dos insumos

- `inventory <directory> --json` implementado com SHA-256 por streaming, caminhos relativos determinísticos, limites e exclusão de symlinks/reparse points. Imports agrupados com estados `not_in_inventory`, `present_unverified` e `ambiguous`; presença não certifica versão, exports ou ABI.
- `inspect-xvd-header` e `tools/study_update_zip.py` estudam prefixos em memória sem extração, reutilizando o parser C++. Metadados brutos de flags, versão de pacote e FILETIME foram adicionados. A assinatura real minúscula `msft-xvd` e a compilação dos argumentos Unicode no Windows foram corrigidas.
- Insumos locais: Azimuth (23 arquivos, 11 PE AMD64), OSU1 (46 XVDs), OSU2 e OSU3 (8 cada). Hashes completos e CRC dos membros OSU verificados por streaming; assinatura Microsoft e árvore de integridade XVD não verificadas. Sete membros de OSU2/3 são idênticos por SHA-256; `updater.xvd` difere. [Estudo e manifestos](docs/research/input-study.md).
- Validação local Windows x64/MSVC 19.44 Release: os quatro grupos CTest passaram com fixtures sintéticas. Criação de symlinks e junctions foi recusada pelo ambiente local; esses casos estão implementados, mas foram pulados neste host. Linux/macOS não foram executados nesta sessão. Não há benchmark ou compatibilidade de runtime demonstrados.
- Arquivos originais preservados em Downloads; nenhuma extração, execução de membros, cópia de firmware ou dependência proprietária adicionada. Alterações de implementação permanecem locais até commit/revisão.

## 2026-11-04 — M0 publicado na `main`

- Repositório existente iniciado com CLI, biblioteca e testes C++20/CMake. Primeiro commit de documentação: `0edf8ca`; incremento funcional M0: `4ad22ab`.
- `inspect <file> [--json]` lê **sem copiar ou modificar** cabeçalhos XVD (metadados, sem validar assinatura ou descriptografar) e PE32+ AMD64 (características, DLLs e símbolos importados).
- Validação local inicial: build Linux concluído e **2 testes CTest aprovados** com fixtures sintéticas. O workflow GitHub Actions está configurado para Windows, Linux e macOS; a execução dos runners e todos os targets ARM64 **não estão certificados** por este registro.
- **Nenhum componente original do SystemOS foi executado.** Não existem primeira imagem, boot da dashboard, Guide, launcher gráfico, backend de GameOS, jogo executado, renderizador ou Release para usuários.
- Arquitetura provisória: inspeção e inventário compartilhados, fronteiras separadas de SystemOS e GameOS, execução x86-64 direta apenas onde viável e VM/híbrido quando necessário. Ver [docs/M0.md](docs/M0.md).

## Bloqueio atual

Para alcançar a primeira imagem autêntica, são necessários um componente original do SystemOS **legalmente legível** e seus recursos da mesma versão, mais um mapa de dependências (PE/WinRT/NT, pacote, composição, broker e dispositivos). O XVD reconhecido pelo inspetor não fornece esses componentes automaticamente.

**Próximo incremento:** [docs/NEXT-TASK.md](docs/NEXT-TASK.md). O diagnóstico por pacote e as referências SystemOS já existem. Falta um conjunto original legível para identificar o shell, fixar seu manifesto por versão, mapear PE/WinRT/NT/recursos/dispositivos e apresentar sua superfície gráfica verificada. A pré-checagem retorna bloqueio explícito; não simula a dashboard.

**Regra de leitura:** status acima é evidência de ferramentas de inspeção e infraestrutura gráfica sintética, não compatibilidade de software Xbox One. Toda nova afirmação de boot, imagem ou jogabilidade precisa de teste real e versão/hash identificados.
