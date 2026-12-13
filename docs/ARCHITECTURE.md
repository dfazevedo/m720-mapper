# Arquitetura (v4.0.0 — Win32 Puro + HID++ via Kernel)

Referência técnica da versão `v4.0.0` em C++20 Win32 puro (sem C++/WinRT, sem `BluetoothApis.dll`, sem SetupAPI e sem Shell32).

## Por que v4 trocou GATT legado (`00010001`) por HID++ via Kernel (`0xFF43 / 0x0202`)

O Logitech M720 Triathlon expõe HID++ 2.0 sobre BLE em duas interfaces simultâneas:
1. O serviço GATT proprietário legado (`00010000-...` / característica `00010001`).
2. A coleção padrão HOGP HID++ (`UsagePage = 0xFF43`, `Usage = 0x0202`, relatórios de 20 bytes) gerenciada pelo driver de kernel `HidBthLE.sys` do Windows (o mesmo transporte utilizado pelo Logi Options+).

Após ciclos de fechamento/abertura da tampa do notebook, Modern Standby ou reconexões rápidas no Easy-Switch, o firmware do M720 passa a rotear as notificações espontâneas de botão (`0x1B04`) exclusivamente pela coleção HID++ `0xFF43`, deixando a característica GATT `00010001` silenciosa mesmo com CCCD ativo. Usar diretamente o dispositivo HID++ do kernel resolve essa falha na raiz e elimina toda a camada `BluetoothGATT*` / CCCD.

## Componentes

| Arquivo | Responsabilidade |
| --- | --- |
| [src/main.cpp](../src/main.cpp) | Entrada GUI Win32 (`__argc`/`__wargv`), CLI (`--install`/`--uninstall`/`--status`/`--stop`), singleton, eventos IPC, log Win32 direto |
| [src/core.hpp](../src/core.hpp) | Interface do núcleo e callback de log |
| [src/core.cpp](../src/core.cpp) | Descoberta HID++ `CfgMgr32` + `hid.dll`, monitor `DevCreateObjectQuery` + PnP + Lid/Display/Power/Session + Raw Input sob demanda, transporte overlapped `ReadFile`/`WriteFile` com cache e `SendInput` |
| [src/protocol.hpp](../src/protocol.hpp) | Pacotes HID++ de 18 bytes e relatórios HID longos de 20 bytes (`0x11 0xFF ...`), detecção de reconexão `0x1D4B`, snapshot, plano de restauração, backoff adaptativo e detecção de pressões |
| [tests/protocol_tests.cpp](../tests/protocol_tests.cpp) | Testes unitários em tempo de compilação e execução independentes de Bluetooth |
| [scripts](../scripts) | Scripts PowerShell opcionais de instalação/remoção |

## Fluxo de reconexão e monitoramento

1. **Detecção nativa de estado BLE e eventos do sistema (`Monitor`):**
   - `DevCreateObjectQuery` (`cfgmgr32.dll`, `DevObjectTypeAEP`, `DevQueryFlagUpdateResults`) acompanha `System.Devices.Aep.DeviceAddress` e `System.Devices.Aep.IsConnected` para dispositivos BLE pareados sem carregar o stack C++/WinRT.
   - `CM_Register_Notification` monitora chegada e remoção de interfaces `GUID_DEVINTERFACE_HID`.
   - `PowerRegisterSuspendResumeNotification` (`PowrProf.dll`), `RegisterPowerSettingNotification` (`GUID_LIDSWITCH_STATE_CHANGE` e `GUID_CONSOLE_DISPLAY_STATE`) e `WTSRegisterSessionNotification` (`WTS_SESSION_UNLOCK`) disparam rearmamento automático ao abrir a tampa, acordar do Modern Standby ou desbloquear a sessão.
   - `RawInputWake` mantém uma janela `HWND_MESSAGE` (que também trata `WM_ENDSESSION`, `WM_POWERBROADCAST` e `WM_WTSSESSION_CHANGE`) e ativa `RIDEV_INPUTSINK` **somente enquanto o mouse está desconectado**. No primeiro pacote HID do M720 (`VID&02046D_PID&B015`), desregistra o Raw Input imediatamente (0% CPU enquanto ativo) e acorda o laço de conexão.
2. **Descoberta direta da coleção HID++ (`0xFF43 / 0x0202`) e cache (`DeviceCache`):**
   - `CM_Get_Device_Interface_ListW(GUID_DEVINTERFACE_HID)` filtra interfaces do M720 (`vid&02046d_pid&b015`) e valida `UsagePage == 0xFF43`, `Usage == 0x0202` e relatórios de 20 bytes via `HidD_GetPreparsedData` / `HidP_GetCaps`.
   - Após o primeiro handshake frio (`Ping` + `0x1B04` + leitura de baseline dos 3 CIDs), o caminho HID++, o índice do recurso e o snapshot ficam em cache por endereço BLE.
3. **Leitura contínua e rearmamento rápido:**
   - Uma thread dedicada executa `ReadFile` overlapped (cancelável via `CancelIoEx`) no handle HID++ (`FILE_FLAG_OVERLAPPED`), despachando respostas síncronas para comandos de configuração, notificações de botão `0x1B04` e notificações `0x1D4B` (wireless reconnect) para rearmamento instantâneo.
   - Os 3 desvios (`0x0053`, `0x0056`, `0x00D0`) são escritos em ~22 ms cada via `WriteFile` overlapped, sem gerenciamento de CCCD.
   - Em qualquer divergência ou remoção do handle HID, o cliente recicla a conexão automaticamente com fallback para descoberta completa.
4. **Concorrência de entrada:**
   - A thread leitora extrai os CIDs recém-pressionados sob `mutex`, libera o lock e então chama `SendInput` (com `wVk` e `wScan` via `MapVirtualKeyW`), evitando bloquear o fluxo de relatórios HID++.
5. **Resiliência e restauração:**
   - A restauração dos CIDs só é executada em encerramento explícito (`--stop` ou `WM_ENDSESSION`) enquanto o link ainda está válido.
   - Falhas transitórias de transporte, PnP ou monitor são registradas e recuperadas com backoff adaptativo (`50 → 100 → 150 → 250 → 500 → 1000 ms`), mantendo o processo residente ativo continuamente.
