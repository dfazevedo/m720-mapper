# Guia de revisão

Preparado em 03/12/2026 para revisão do código nativo, com referência ao commit `733a146`. Leia [ARCHITECTURE.md](ARCHITECTURE.md) para o fluxo e os responsáveis por cada operação. A documentação distingue o comportamento implementado das evidências históricas de execução.

No GitHub, consulte o [repositório](https://github.com/dfazevedo/m720-mapper), a [release v2.0.0](https://github.com/dfazevedo/m720-mapper/releases/tag/v2.0.0), as [execuções de CI](https://github.com/dfazevedo/m720-mapper/actions), a [árvore de fontes](https://github.com/dfazevedo/m720-mapper/tree/main/src) e o [README](https://github.com/dfazevedo/m720-mapper/blob/main/README.md).

## Confirmar a versão antes de testar

As medições e os testes de hardware abaixo foram realizados em novembro de 2026. Eles não comprovam uma instalação ativa hoje. Em 03/12, a verificação do orquestrador constatou que o executável anteriormente instalado não estava mais no caminho esperado. Este trabalho de documentação não reinstalou nem iniciou o programa.

A toolchain local foi removida por solicitação do usuário após a entrega. `build/` pode conter executáveis e resultados antigos. Confira o commit, o estado do checkout e o SHA-256 do executável que será revisado. Não infira que um binário em `build/` foi gerado a partir das fontes atuais.

```powershell
git status --short
git rev-parse HEAD
Get-FileHash -LiteralPath .\build\Release\M720Mapper.exe -Algorithm SHA256
```

Para uma release publicada, confira o hash contra o checksum daquela release. Para validar alterações locais, faça uma compilação nova e registre commit, configuração, compilador, SDK e hash resultante.

## Compilar e executar os testes

São necessários Windows x64, CMake 3.21 ou superior, MSVC do Visual Studio Build Tools 2022 e Windows SDK com cabeçalhos C++/WinRT. O build original usou MSVC 19.44 e SDK 10.0.26100.0. A configuração exige C++20 e CRT estático. Reinstalar ferramentas no laptop do usuário exige respeitar a solicitação anterior de remoção.

```powershell
cmake -S . -B build-review -G "Visual Studio 17 2022" -A x64 -DBUILD_TESTING=ON
cmake --build build-review --config Release
ctest --test-dir build-review -C Release --output-on-failure
Get-FileHash -LiteralPath .\build-review\Release\M720Mapper.exe -Algorithm SHA256
```

O workflow [Windows build](../.github/workflows/windows.yml) também compila e executa CTest. `protocol_tests` verifica framing de 18 bytes, função/software ID, correspondência e erro de resposta, leitura de reporting, ordem de pressões, deduplicação e plano de restauração parcial em ordem inversa. Parte das verificações usa `static_assert`. Esse teste não abre Bluetooth nem injeta teclas, e não exercita o monitor, as APIs nativas, a ACL ou o instalador.

## Evidência histórica

O M720 BLE respondeu com HID++ 4.5 e recurso `0x1B04` no índice `0x0B`, versão 3. O usuário confirmou copiar, colar e Print Screen. A validação coordenada incluiu dois retornos Easy-Switch e um ciclo de desligar e ligar o mouse. A parada confirmou a restauração dos três CIDs por leitura.

Foi encontrado e corrigido um timeout de `--probe` quando a parada anterior deixava o CCCD desabilitado. A versão final habilita notificações temporariamente em `--probe`/`--listen` e restaura o estado anterior. A validação histórica incluiu esses diagnósticos após a parada. Confirme novamente esse caminho ao revisar uma nova build.

Novo logon, início com mouse ausente, suspensão/retorno controlados e uma sequência de dez ciclos não foram validados na entrega. Os testes físicos observados não demonstram estabilidade em todos esses cenários.

## Memória e CPU

O benchmark de novembro usou um laptop Windows, 21 amostras a cada 30 s, durante dez minutos em repouso com o mouse conectado. O legado inclui os dois processos, Mapper C# e lançador. A build nativa medida tinha o mesmo código residente da versão final, cuja alteração posterior ficou nos diagnósticos.

| Métrica | Legado | Nativo |
| --- | ---: | ---: |
| Residente, mediana / pico amostrado | 46,094 / 46,262 MiB | 17,348 / 17,496 MiB |
| Privada comprometida, mediana / máximo amostrado | 31,762 / 31,836 MiB | 2,957 / 3,168 MiB |
| Acréscimo de CPU do processo em dez minutos | 0 s | 0,0157 s |
| Faixa de handles | 524–526 | 214–222 |

As medianas caíram aproximadamente 62% em residente e 91% em privada. A meta de 5 MiB privados foi atingida. A meta de 10 MiB residentes ficou sem atingir. Os picos são os maiores valores amostrados, sem garantia de capturar transientes entre amostras.

Em uma inspeção separada do working set, 15,17 MiB dos 17,21 MiB residentes eram páginas compartilhadas. O total residente inclui DLLs do Windows e não equivale à memória privada comprometida nem ao custo físico incremental exclusivo do programa. Essa inspeção separada não deve substituir a série do benchmark.

Para repetir, registre os PIDs e some todos os processos relevantes de cada versão. Colete `WorkingSet64`, `PrivateMemorySize64`, `HandleCount` e a diferença de `TotalProcessorTime` entre início e fim. Use as mesmas condições de conexão e repouso e anote eventos de reconexão ocorridos na janela. O contador de CPU mede tempo do processo, sem incluir toda a pilha Bluetooth do sistema.

Oportunidades de memória devem partir de um perfil de páginas e alocações. A detecção WinRT carrega componentes compartilhados de COM, enumeração e consulta de dispositivos. Uma alternativa de monitoramento precisaria demonstrar recuperação de conexão equivalente antes de substituir esse caminho. Examine também acúmulo de endpoints, referências de callbacks, handles e buffers após vários ciclos. Não use `EmptyWorkingSet` ou limites artificiais para apresentar redução de consumo.

## Incidente de 11/11 e reprodução pendente

Em 11/11/2026, às 21:42 no fuso UTC−03:00, o processo residente foi constatado ausente. A última mensagem anterior registrava desconexão às 21:01:24. Nesse mesmo segundo, os eventos Kernel-Power 507/566 indicavam saída de Modern Standby. Os registros consultados não mostraram reboot, logoff ou relatório WER de crash do Mapper que explicasse o encerramento. Reiniciar o programa recuperou o estado ativo e os três atalhos.

A causa permanece desconhecida. A coincidência temporal com a retomada é uma pista para reprodução, sem demonstrar um defeito específico de callback, Bluetooth ou suspensão. A hora exata e o código de saída do processo anterior não foram capturados.

O próximo teste pertinente é uma sessão coordenada de suspensão/retorno, com uma única instância. Registre commit/hash, PID, estado inicial, horário/fuso e as últimas mensagens do log. Após a retomada, confira se o mesmo PID existe, o código de `--status`, a ativação dos atalhos e os eventos correspondentes do Windows. Se o processo desaparecer, preserve os artefatos antes de reiniciar e separe encerramento normal, saída por erro e término externo quando houver evidência.

## Pontos para revisão

| Área | Questão a verificar |
| --- | --- |
| Reconexão | O evento de perda de cada `Link` permanece sinalizado em um retorno rápido? O handle e o snapshot são sempre da mesma geração lógica? O sistema pode atrasar ou omitir a mudança AEP? |
| Callback GATT | O token, `weak_ptr` e referência forte cobrem callbacks já em andamento no teardown? O listener pode capturar dados cuja vida útil terminou? Verifique a ordem dos mutexes. |
| Callback e entrada | SendInput e log rodam sob o mutex da sessão. Avalie latência, envios parciais, teclas físicas já pressionadas e bloqueio por UIPI. O estado ativo confirma o armamento, sem confirmar entrega ao aplicativo de destino. |
| Rollback | A tentativa fica registrada antes da escrita? Falhas entre ACK e readback, flags inicialmente ativas, remapeamento prévio e desconexão durante a restauração mantêm o estado consistente? |
| CCCD | A configuração anterior é preservada em sucesso e exceção de `--run`, `--probe` e `--listen`? Os testes distinguem reporting dos botões de assinatura de notificações? |
| Timeout e parada | Os 3 s limitam a espera pela resposta após a escrita. Chamadas GATT síncronas podem durar além disso. O limite IPC de 45 s e os limites do instalador não cancelam essas chamadas. |
| Readiness e IPC | `--status` usa 0 ativo, 1 aguardando, 3 parado, 4 inicializando/retry e 2 erro. Analise corridas entre mutex, criação dos eventos e saída do processo. A ACL cobre o usuário no namespace de sessão, com mutex de transporte separado por compatibilidade. |
| Instalação | Verifique backup e hash, falhas antes/depois da substituição, espera do lançador legado e recuperação incompleta. O instalador aceita 0/1, ou somente 0 com `-RequireActive`; a remoção exige parada graciosa antes de apagar o executável. |
| Diagnóstico e log | `--probe`/`--listen` excluem o residente pelo mutex. `--diagnose` faz leitura direta. Falhas de escrita/rotação do log podem omitir mensagens, portanto ausência de erro no log não prova saída normal. |

Os comandos de dispositivo alteram estado ou geram entrada durante `--run`. Faça esses testes em janela coordenada, após encerrar a instância anterior graciosamente. Prefira `Start-Process -Wait -PassThru` ao capturar códigos do executável GUI no PowerShell. Os caminhos relativos deste guia partem da raiz do repositório.

As referências de protocolo e APIs estão no [README](../README.md), e a licença está em [LICENSE](../LICENSE). Relatórios públicos devem usar descrições anonimizadas e trechos mínimos, sem endereços de dispositivo, logs completos ou caminhos pessoais.
