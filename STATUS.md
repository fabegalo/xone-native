# STATUS — xone-native

## Estado atual — 2026-12-13

O objetivo é gameplay em Fidelity. A captura offline saiu do runtime em `37da504` após a recusa de um alias misto no FH2. O histórico e o motivo estão em [NEXT-TASK](docs/NEXT-TASK.md). O teste de referência é o título com entrada, som e imagem. A primeira meta de fluidez é superar 5 FPS sustentados. Verificar também a velocidade da simulação.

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
| Conteúdo, SystemOS e UI | Catálogo e inspeção identificam originais. AppModel e bootstrap ficam separados da execução ERA. O dashboard local usa o supervisor compartilhado. A apresentação do frontend em `platform` não mede gameplay. |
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

- Biblioteca `xboxone_presentation` (`include/xboxone_native/presentation.h`, `src/presentation.cpp`, `src/presentation_d3d12.cpp`) implementada em C++20 para Windows x64, sem dependências externas além do Windows SDK (`user32`, `d3d12`, `dxgi`, `dxguid`).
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

**Próximo incremento:** [docs/NEXT-TASK.md](docs/NEXT-TASK.md). O diagnóstico por pacote, as referências SystemOS e o backend de apresentação Windows x64 (`xboxone_presentation`) já existem. Falta um conjunto original legível para identificar o shell, fixar seu manifesto por versão, mapear PE/WinRT/NT/recursos/dispositivos e entregar sua superfície gráfica verificada ao `Presenter`. A pré-checagem retorna bloqueio explícito; não simula a dashboard.

**Regra de leitura:** status acima é evidência de ferramentas de inspeção e infraestrutura gráfica sintética, não compatibilidade de software Xbox One. Toda nova afirmação de boot, imagem ou jogabilidade precisa de teste real e versão/hash identificados.
