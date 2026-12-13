# M720 Mapper

[English](README.md)

Remapeador nativo ultraleve em Win32 puro para Windows x64 e Logitech M720 Triathlon pareado via Bluetooth LE (PID B015).

A Logitech fabrica o mouse M720 Triathlon. O M720 Mapper é um projeto independente, sem afiliação com a Logitech.

| Botão | Atalho |
| --- | --- |
| Avançar | Ctrl+C |
| Voltar | Ctrl+V |
| Polegar / gesto | Print Screen |

O clique central, a inclinação da roda e a rolagem mantêm o comportamento normal. A ação de Print Screen segue a configuração do Windows.

## Instalação rápida (notebook pessoal e corporativo)

Baixe o `M720Mapper.exe` da última Release no GitHub e execute no Prompt de Comando ou PowerShell — **sem privilégios de administrador, sem runtime externo e sem precisar liberar scripts PowerShell**:

```powershell
.\M720Mapper.exe --install
```

Esse comando copia o executável para `%LOCALAPPDATA%\M720Mapper`, registra a inicialização automática do usuário em `HKCU\Software\Microsoft\Windows\CurrentVersion\Run` e inicia o processo em segundo plano sem janela.

Para atualizar automaticamente para a última Release do GitHub (baixa, valida SHA-256, encerra a instância atual, substitui o executável e reinicia):

```powershell
& "$env:LOCALAPPDATA\M720Mapper\M720Mapper.exe" --update
```

Para parar e remover tudo de forma limpa:

```powershell
.\M720Mapper.exe --uninstall
```

(Os scripts PowerShell opcionais em `scripts/` também continuam disponíveis.)

## Comandos

```powershell
.\M720Mapper.exe                  # Executa oculto em segundo plano
.\M720Mapper.exe --install        # Instala em %LOCALAPPDATA%\M720Mapper, ativa startup e inicia
.\M720Mapper.exe --update         # Atualiza direto da última Release no GitHub (valida SHA-256)
.\M720Mapper.exe --update --force # Rebaixa e reinstala a última Release mesmo se já estiver atual
.\M720Mapper.exe --uninstall      # Encerra, remove startup e apaga o executável instalado
.\M720Mapper.exe --version        # Exibe a versão
.\M720Mapper.exe --status         # Status na sessão (0=ativo, 1=aguardando, 3=parado, 4=iniciando, 2=erro)
.\M720Mapper.exe --stop           # Restaura o reporting do mouse e encerra graciosamente
.\M720Mapper.exe --run            # Executa em primeiro plano exibindo logs
.\M720Mapper.exe --diagnose       # Diagnóstico somente leitura da interface HID++ (0xFF43)
.\M720Mapper.exe --probe          # Consulta versão HID++ e estado dos botões
.\M720Mapper.exe --listen 30      # Escuta botões já desviados (1-120s)
```

O log fica em `%LOCALAPPDATA%\M720Mapper\Mapper.log` (limite de 1 MiB com rotação `.1`).

## Como a v4 funciona

- **Transporte nativo HID++ via kernel (`0xFF43 / 0x0202`, sem `BluetoothApis.dll`):** fala diretamente com a coleção HID++ Bluetooth LE gerenciada pelo driver de kernel do Windows (`HidBthLE`, relatórios longos HID++ 2.0 de 20 bytes via `ReadFile`/`WriteFile` overlapped e `hid.dll`) — o mesmo transporte usado pelo Logi Options+. Elimina definitivamente o travamento silencioso da característica GATT legada (`00010001`) que ocorria ao fechar/abrir a tampa do notebook, sair de Modern Standby ou trocar no Easy-Switch.
- **Win32 puro (sem WinRT, sem SetupAPI, sem Shell32):** usa `cfgmgr32.dll` (`DevCreateObjectQuery`, `CM_Get_Device_Interface_ListW`, `CM_Register_Notification`), `hid.dll`, `PowrProf.dll`, `Wtsapi32.dll`, `User32.dll` e `Advapi32.dll` com CRT estático.
- **Recuperação rápida no Easy-Switch e tampa/suspensão:** faz cache do caminho HID++, índice `0x1B04` e snapshot por endereço BLE; acorda instantaneamente via Raw Input sob demanda (0% de CPU enquanto ativo), notificações HID++ `0x1D4B`, `GUID_LIDSWITCH_STATE_CHANGE`, `GUID_CONSOLE_DISPLAY_STATE`, `PowerRegisterSuspendResumeNotification` e `WTS_SESSION_UNLOCK`. Rearma em **~125 ms** ao abrir a tampa/desbloquear e **~170 ms** no Easy-Switch.
  - *Limitação do firmware do M720:* o desvio (`divert`) do recurso `0x1B04` fica em RAM volátil do mouse e zera a cada troca de canal no Easy-Switch; cliques dados durante a pequena janela de ~170 ms do rearmamento ainda disparam a função padrão de fábrica.
- **Pronto para ambiente corporativo:** executável único independente (~472 KB), sem elevação, `SendInput` com scan codes (`MapVirtualKeyW`) para compatibilidade com RDP/VDI/terminais. Por regra de segurança do Windows (UIPI), processos sem elevação não enviam teclas para janelas elevadas (Administrador).

## Medições reais no Windows 11 x64

| Métrica | Legado C# (v1) | Nativo WinRT (v2) | Win32 GATT (v3) | **Win32 HID++ Kernel (v4)** |
| --- | ---: | ---: | ---: | ---: |
| Memória privada comprometida | 31,76 MiB | 3,11 MiB | ~1,40 MiB | **~1,55 MiB** |
| Working set (recém-iniciado) | 46,09 MiB | 17,35 MiB | ~8,05 MiB | **~8,60 MiB** |
| DLLs carregadas | — | 41 | 30 | **27** |
| Handles abertos | 525 | 216 | ~150 | **~151** |
| Rearmamento (frio / Easy-Switch / tampa) | — | 1–3 s | ~200–1100 ms | **297 ms / 172 ms / 125 ms** |
| Tamanho do executável | — | 565 KB | ~495 KB | **472 KB** |

## Compilar

Requer Windows x64, MSVC (Visual Studio 2022 Build Tools), Windows SDK e CMake 3.21+:

```powershell
cmake -S . -B build -A x64 -DBUILD_TESTING=ON
cmake --build build --config Release
ctest --test-dir build -C Release --output-on-failure
```

Detalhes técnicos em [docs/ARCHITECTURE.md](docs/ARCHITECTURE.md).
Referências de protocolo e APIs: [Logitech HID++ 2.0](https://github.com/Logitech/cpg-docs/blob/master/hidpp20/README.rst), [recurso 0x1B04](https://lekensteyn.nl/files/logitech/x1b04_specialkeysmsebuttons.html), [Microsoft Bluetooth LE](https://learn.microsoft.com/en-us/windows/win32/api/bluetoothleapis/).
