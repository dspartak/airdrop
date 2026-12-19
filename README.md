# AirDrop Win32 (LAN + Bluetooth RFCOMM)

Лёгкое автономное Win32-приложение в системном трее для быстрой передачи файлов между ПК в локальной сети (UDP discovery + TCP stream) и по Bluetooth RFCOMM.

## Состав
- `AirDrop.exe` — готовый автономный x64 исполняемый файл (статическая линковка, без внешних DLL и без консольного окна).
- `airdrop.cpp` — исходный код на C++20 (WinSock2 + Bluetooth RFCOMM + Win32 Tray UI).
- `build.ps1` — скрипт сборки через LLVM-MinGW (`x86_64-w64-mingw32-clang++`).

## Как работает
- После запуска появляется иконка в системном трее: **AirDrop Win32 (LAN + Bluetooth)**.
- **LAN Discovery:** UDP broadcast на порту `54545`, передача файлов по TCP на порту `54546`.
- **Bluetooth:** передача по `AF_BTH` / `BTHPROTO_RFCOMM` (канал `17`). Для отправки по BT укажите MAC-адрес второго спаренного ПК в `send_via_bluetooth` и пересоберите через `.\build.ps1`.
- **Папка приёма:** `%USERPROFILE%\Downloads\AirDropLAN` (создаётся автоматически; при входящем файле показывается запрос подтверждения).

## Сборка
```powershell
.\build.ps1
```
