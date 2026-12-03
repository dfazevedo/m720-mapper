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

Para parar e remover tudo de forma limpa:

```powershell
.\M720Mapper.exe --uninstall
```

(Os scripts PowerShell opcionais em `scripts/` também continuam disponíveis.)

## Comandos

```powershell
.\M720Mapper.exe             # Executa oculto em segundo plano
.\M720Mapper.exe --install   # Instala em %LOCALAPPDATA%\M720Mapper, ativa startup e inicia
.\M720Mapper.exe --uninstall # Encerra, remove startup e apaga o executável instalado
.\M720Mapper.exe --status    # Status na sessão (0=ativo, 1=aguardando, 3=parado, 4=iniciando, 2=erro)
.\M720Mapper.exe --stop      # Restaura o reporting do mouse e encerra graciosamente
.\M720Mapper.exe --run       # Executa em primeiro plano exibindo logs
.\M720Mapper.exe --diagnose  # Diagnóstico somente leitura da característica GATT
.\M720Mapper.exe --probe     # Consulta versão HID++ e estado dos botões
.\M720Mapper.exe --listen 30 # Escuta botões já desviados (1-120s)
```

O log fica em `%LOCALAPPDATA%\M720Mapper\Mapper.log` (limite de 1 MiB com rotação `.1`).

## Como a v3 funciona

- **Win32 puro (sem WinRT, sem SetupAPI, sem Shell32):** usa `cfgmgr32.dll` (`DevCreateObjectQuery`, `CM_Get_Device_Interface_ListW`, `CM_Register_Notification`), `BluetoothApis.dll`, `PowrProf.dll`, `User32.dll` e `Advapi32.dll` com CRT estático.
- **Reconexão rápida no Easy-Switch (~200 ms após o link BLE):** faz cache do caminho GATT, característica, descritor CCCD, índice HID++ (`0x1B04`) e snapshot por endereço; acorda no primeiro pacote HID do mouse via Raw Input sob demanda (desregistrado com 0% de CPU enquanto ativo); usa `BLUETOOTH_GATT_FLAG_WRITE_WITHOUT_RESPONSE` e backoff adaptativo (`50 → 100 → 150 → 250 → 500 → 1000 ms`).
  - *Limitação do firmware do M720:* o desvio (`divert`) do recurso `0x1B04` fica em RAM volátil do mouse e zera a cada troca de canal no Easy-Switch; cliques dados durante a pequena janela de ~200 ms do rearmamento BLE ainda disparam a função padrão de fábrica.
- **Recuperação de Modern Standby / suspensão:** escuta `PowerRegisterSuspendResumeNotification` e revalida/rearma automaticamente ao acordar; erros transitórios de Bluetooth/PnP nunca derrubam o processo residente.
- **Pronto para ambiente corporativo:** executável único independente, sem elevação, `SendInput` com scan codes (`MapVirtualKeyW`) para compatibilidade com RDP/VDI/terminais. Por regra de segurança do Windows (UIPI), processos sem elevação não enviam teclas para janelas elevadas (Administrador).

## Medições reais no Windows 11 x64

| Métrica | Legado C# (v1) | Nativo WinRT (v2) | **Win32 Puro (v3)** |
| --- | ---: | ---: | ---: |
| Memória privada comprometida | 31,76 MiB | 3,11 MiB | **~1,40 MiB** |
| Working set (recém-iniciado) | 46,09 MiB | 17,35 MiB | **~8,05 MiB** |
| DLLs carregadas | — | 41 | **25** |
| Handles abertos | 525 | 216 | **~143** |
| Tamanho do executável | — | 565 KB | **~495 KB** |

## Compilar

Requer Windows x64, MSVC (Visual Studio 2022 Build Tools), Windows SDK e CMake 3.21+:

```powershell
cmake -S . -B build -A x64 -DBUILD_TESTING=ON
cmake --build build --config Release
ctest --test-dir build -C Release --output-on-failure
```

Detalhes técnicos em [docs/ARCHITECTURE.md](docs/ARCHITECTURE.md).
Referências de protocolo e APIs: [Logitech HID++ 2.0](https://github.com/Logitech/cpg-docs/blob/master/hidpp20/README.rst), [recurso 0x1B04](https://lekensteyn.nl/files/logitech/x1b04_specialkeysmsebuttons.html), [Microsoft Bluetooth LE](https://learn.microsoft.com/en-us/windows/win32/api/bluetoothleapis/).
