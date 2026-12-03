# Arquitetura

Referência para revisão do código nativo C++20 de `v2.0.0`, baseada no commit `733a146`. Leitura conferida em 03/12/2026. As validações de hardware citadas em [REVIEW.md](REVIEW.md) são históricas.

## Componentes

| Arquivo | Responsabilidade |
| --- | --- |
| [src/main.cpp](../src/main.cpp) | Entrada GUI Win32, CLI, singleton, eventos IPC, log e códigos de saída |
| [src/core.hpp](../src/core.hpp) | Interface do núcleo e callback de log |
| [src/core.cpp](../src/core.cpp) | Descoberta SetupAPI, monitor WinRT, transporte GATT, sessão de reporting e SendInput |
| [src/protocol.hpp](../src/protocol.hpp) | Pacotes HID++, respostas, snapshot e detecção de novas pressões |
| [tests/protocol_tests.cpp](../tests/protocol_tests.cpp) | Testes independentes de Bluetooth para protocolo e plano de restauração |
| [scripts](../scripts) | Instalação por usuário, migração e remoção |

O executável usa subsystem Windows e CRT estático. Sem argumentos, fica residente sem criar janela. `--run` executa o mesmo núcleo e tenta escrever também no console do processo pai. Os comandos e seus códigos estão no [README em português](../README.pt-BR.md).

## Da conexão à tecla

1. `Monitor` observa dispositivos BLE pareados por `DeviceWatcher`, com as propriedades AEP de endereço e conexão. A indicação de nome contendo `M720` orienta novas tentativas enquanto a interface ainda aparece.
2. SetupAPI enumera interfaces BLE/GATT. O filtro exige o fabricante Logitech e PID B015 no caminho. O endereço do caminho é associado ao AEP correspondente apenas em memória.
3. `connect` adquire um novo `Link` antes de abrir o handle. Procura o serviço `00010000-0000-1000-8000-011f2000046d` e a característica `00010001-0000-1000-8000-011f2000046d`, gravável e notificável.
4. `Transport` registra notificações, habilita o CCCD se necessário e valida a raiz HID++ com ping e desafio. Consulta o índice dinâmico do recurso `0x1B04`.
5. A sessão captura o reporting dos três CIDs, ativa o bit de desvio temporário e confirma cada alteração por leitura. Somente então instala o listener e sinaliza `active`.
6. `Buttons` identifica novas pressões. `send` chama SendInput com Ctrl+C para `0x0056`, Ctrl+V para `0x0053` e Print Screen para `0x00D0`.

A função de envio usa pares de pressionar/soltar, com liberação de Ctrl após a letra e a flag de tecla estendida para Print Screen. A lista retornada por `Buttons` mantém a ordem do evento e elimina repetições enquanto o botão continua pressionado. A classe aceita até quatro CIDs reportados e produz ações apenas para os três alvos.

## Formato HID++ neste transporte

Cada payload GATT tem exatamente 18 bytes. O callback descarta outros tamanhos.

| Offset | Conteúdo |
| --- | --- |
| 0 | Índice do recurso |
| 1 | Função no nibble alto e software ID no nibble baixo |
| 2–17 | Parâmetros ou resultado, em big-endian para palavras de 16 bits |

Os bytes `11 FF` de um relatório HID++ longo convencional ficam fora desse payload BLE. Uma requisição usa `(function << 4) | software_id`, com IDs de 1 a 15, inicialmente `0xD`. Existe uma transação pendente por transporte. A resposta deve repetir recurso e função/software ID. Um pacote iniciado por `FF`, seguido de recurso e endereço da função, é tratado como erro do dispositivo. Notificações têm software ID zero e passam pelo filtro específico do listener.

O ping usa recurso zero, função 1 e um desafio ecoado. A consulta da raiz usa função zero e parâmetros `1B 04`. O índice `0x0B` e a versão 3 foram observados no hardware testado, mas o código resolve o índice a cada sessão.

## Reconexão e geração da sessão

Cada `Link` funciona como uma geração lógica, com evento manual de perda. Ao receber desconexão, remoção do AEP ou parada do watcher, o monitor sinaliza esse evento. O retorno do mesmo endereço não limpa o evento antigo. Uma nova aquisição cria outro objeto `Link`, outro handle GATT e outro snapshot.

Enquanto o mouse está desconectado, o núcleo espera eventos de mudança ou parada sem timer periódico. Se houver candidato conectado ou indicação AEP de M720 online, aplica um intervalo de 2,5 s para tentar obter a interface. A espera ativa também termina pelo evento de perda do `Link`. Uma parada do watcher provoca a recriação do monitor.

A geração depende das notificações do Windows. Ela não detecta por conta própria uma perda física que o sistema ainda não tenha informado. O código atual não envia heartbeat periódico durante o estado ativo.

## Concorrência e vida útil dos callbacks

O fluxo principal realiza as operações GATT e a restauração. Callbacks WinRT atualizam `MonitorState` sob mutex e capturam um `shared_ptr` desse estado. `active` é uma referência fraca ao `Link`; o transporte mantém sua referência forte.

O callback GATT recebe um token numérico. Um registro global protegido por mutex associa esse token a um `weak_ptr<Notifications>`. O callback obtém uma referência forte antes de usar os dados, libera o mutex global e então bloqueia o mutex da sessão. O estado guarda a resposta pendente, seu evento e o listener. Isso permite que uma notificação já em andamento mantenha o estado vivo durante o teardown.

O teardown limpa o listener sob o mutex da sessão, remove o token do registro e desregistra o evento nativo. A limpeza do listener espera uma invocação concorrente terminar. O processamento dos botões, SendInput e eventual log de erro acontecem dentro desse callback e desse mutex. As fronteiras de exceção e o tempo gasto nesses trechos são pontos de revisão.

## Snapshot, rollback e CCCD

`ReportingPlan` captura CID, flags e remapeamento interno. Registra cada tentativa antes da escrita, pois um timeout pode ocorrer depois de o firmware aplicar o comando. `set_divert` altera somente o bit temporário, usando a máscara de validade correspondente. O remapeamento enviado como zero preserva o anterior. Os demais bits e o remapeamento são conferidos em `getCidReporting`.

O M720 testado confirma a escrita com parâmetros zerados. Por isso, o ACK é combinado com uma leitura posterior, em vez de exigir eco dos parâmetros. O encerramento limpa o listener e restaura os CIDs tentados em ordem inversa. Se o `Link` já estiver perdido, abandona o snapshot daquela geração. Erros de restauração na conexão ainda válida resultam em erro de sessão.

O CCCD tem um snapshot próprio. Se a notificação já estava habilitada, ele permanece como estava. Caso precise habilitá-la, a configuração anterior fica salva para restauração. `--probe` e `--listen` também usam esse ciclo com tratamento de exceção e preservam o reporting dos CIDs. `--diagnose` faz leitura direta da característica.

## IPC, singleton e instalação

O mutex de instância e os eventos `stop`, `active`, `waiting`, `finished` e `failed` têm nomes em `Local\M720Mapper.Native.<SID>.*`. O namespace `Local` delimita a sessão Windows, e a DACL concede acesso ao SID do usuário. Esses objetos permitem consultar e encerrar a instância do mesmo usuário e sessão.

Há também `Local\M720Mapper-B015`, com segurança padrão do processo, para exclusão de transporte compatível com o Mapper legado. O residente e os comandos `--probe`/`--listen` o adquirem. `--diagnose` faz apenas leitura e não adquire esse mutex. O desenho seleciona o primeiro dispositivo compatível e mantém uma instância residente por usuário/sessão.

`--stop` sinaliza o evento e aguarda `finished` ou `failed` por até 45 s. `finished` vem após o retorno do núcleo, incluindo o rollback aplicável. O instalador também aguarda a saída do processo antes de substituir arquivos.

O instalador trabalha sem elevação em `%LOCALAPPDATA%\M720Mapper`, faz backup e confere hashes, para graciosamente a versão anterior e inicia a nova. Confirma `--status` antes de trocar HKCU Run e remover os helpers antigos. Aceita ativo ou espera por mouse ausente, conforme `-RequireActive`. A remoção para o processo e preserva logs e backups. As etapas de recuperação ficam nos scripts para auditoria.

O log fica em `Mapper.log`, com rotação ao ultrapassar 1 MiB e uma cópia `.1`. A escrita usa mutex dentro do processo. O log registra horário local e pode omitir mensagens quando a criação, abertura ou rotação do arquivo falha.

As referências públicas de protocolo e APIs constam no [README](../README.md). O projeto usa a [licença MIT](../LICENSE).
