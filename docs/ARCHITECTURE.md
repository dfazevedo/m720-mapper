# Arquitetura (v3.0.0 — Win32 Puro)

Referência técnica da versão `v3.0.0` em C++20 Win32 puro (sem C++/WinRT, sem SetupAPI e sem Shell32).

## Componentes

| Arquivo | Responsabilidade |
| --- | --- |
| [src/main.cpp](../src/main.cpp) | Entrada GUI Win32 (`__argc`/`__wargv`), CLI (`--install`/`--uninstall`/`--status`/`--stop`), singleton, eventos IPC, log Win32 direto |
| [src/core.hpp](../src/core.hpp) | Interface do núcleo e callback de log |
| [src/core.cpp](../src/core.cpp) | Descoberta `CfgMgr32`, monitor `DevCreateObjectQuery` + PnP + Power Resume + Raw Input sob demanda, transporte GATT com cache e `SendInput` |
| [src/protocol.hpp](../src/protocol.hpp) | Pacotes HID++ de 18 bytes, respostas, snapshot, plano de restauração, backoff adaptativo e detecção de pressões |
| [tests/protocol_tests.cpp](../tests/protocol_tests.cpp) | Testes unitários independentes de Bluetooth |
| [scripts](../scripts) | Scripts PowerShell opcionais de instalação/remoção |

## Fluxo de reconexão e monitoramento

1. **Detecção nativa de estado BLE (`Monitor`):**
   - `DevCreateObjectQuery` (`cfgmgr32.dll`, `DevObjectTypeAEP`, `DevQueryFlagUpdateResults`) acompanha `System.Devices.Aep.DeviceAddress` e `System.Devices.Aep.IsConnected` para dispositivos BLE pareados sem carregar o stack C++/WinRT.
   - `CM_Register_Notification` monitora chegada e remoção da interface GATT (`{6e3bb679-4372-40c8-9eaa-4509df260cd8}`).
   - `PowerRegisterSuspendResumeNotification` (`PowrProf.dll`) detecta retomada de S3 e Modern Standby (S0ix) para revalidar o `divert` do mouse após a suspensão.
   - `RawInputWake` mantém uma janela `HWND_MESSAGE` (que também trata `WM_ENDSESSION`) e ativa `RIDEV_INPUTSINK` **somente enquanto o mouse está desconectado**. No primeiro pacote HID do M720 (`VID&02046D_PID&B015`), desregistra o Raw Input imediatamente (0% CPU enquanto ativo) e acorda a thread de conexão sem esperar o atraso do AEP.
2. **Descoberta direta e cache por endereço (`DeviceCache`):**
   - `CM_Get_Device_Interface_ListW` prioriza diretamente o serviço vendor da Logitech (`{00010000-0000-1000-8000-011f2000046d}`), evitando abrir serviços GATT irrelevantes.
   - Após o primeiro handshake frio (`Ping` + `0x1B04` + leitura de baseline dos 3 CIDs), o caminho GATT, a característica, o descritor CCCD, o índice do recurso e o snapshot ficam em cache por endereço BLE.
3. **Rearmamento rápido:**
   - Na reconexão Easy-Switch, o handler de botões é instalado antes dos comandos de desvio.
   - O CCCD é reescrito proativamente (o firmware do M720 limpa a assinatura ao trocar de canal mesmo quando o cache do Windows ainda indica ativo).
   - Os 3 desvios (`0x0053`, `0x0056`, `0x00D0`) são enviados em sequência usando Write Request no 1º pacote (para fila/erro imediato na pilha BLE) e `BLUETOOTH_GATT_FLAG_WRITE_WITHOUT_RESPONSE` nos seguintes, sem leituras redundantes de confirmação.
   - Em qualquer divergência, há fallback automático para descoberta completa.
4. **Concorrência de callback e entrada:**
   - `gatt_notification_callback` extrai os CIDs recém-pressionados sob `state->mutex`, libera o mutex e só então chama `SendInput` (com `wVk` e `wScan` via `MapVirtualKeyW`), evitando bloquear callbacks ou teardown.
5. **Resiliência e restauração:**
   - A restauração dos CIDs e do CCCD só é executada em encerramento explícito (`--stop` ou `WM_ENDSESSION`) enquanto o link ainda está válido.
   - Falhas transitórias de transporte, PnP ou monitor são registradas e recuperadas com backoff adaptativo (`50 → 100 → 150 → 250 → 500 → 1000 ms`), mantendo o processo residente ativo continuamente.
