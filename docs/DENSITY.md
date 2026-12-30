# Density DevTools (fork de iBolo64)

**Density** es un fork de [iBolo64](https://github.com/git9976/iBolo64) (GPL-3.0-or-later) orientado a desarrollo, depuración y previsualización en vivo de apps iOS en Windows x64 sin VM ni Mac.

> **Créditos y licencias:** Density mantiene la licencia **GPL-3.0-or-later** de iBolo64. El diseño del stub `gdb-remote` y del daemon invitado `density-devagent` sigue los patrones de [x86sim](https://github.com/x86sim/x86sim) (GPL-3.0-or-later) y el flujo de recarga/preview de [simbox](https://github.com/anshpay/simbox) (MIT). No incluye ni redistribuye binarios propietarios de Apple.

## Comandos principales (`ibolo64 dev ...`)

```powershell
# 1. Instalación automática (.ipa, .app, .xcarchive) con firma ad-hoc automática
ibolo64 dev install App.app --launch
ibolo64 dev install App.xcarchive --json

# 2. Ciclo build -> install -> launch con watcher automático
ibolo64 dev run App.app --watch
ibolo64 dev run _build\app\Payload\Sample.app --watch --build-cmd "powershell -File tests\app\build.ps1"

# 3. Control de apps (via density-devagent)
ibolo64 dev apps --json
ibolo64 dev launch org.example.idroid.sample --terminate
ibolo64 dev terminate org.example.idroid.sample
ibolo64 dev openurl "https://example.com"
ibolo64 dev uninstall org.example.idroid.sample

# 4. Debug interactivo con LLVM LLDB / lldb-dap (stub gdb-remote en 127.0.0.1)
ibolo64 dev debug org.example.idroid.sample --launch --symbols App.dSYM
ibolo64 dev debug 1234 --no-lldb --json
ibolo64 dev debug org.example.idroid.sample --dap

# 5. Logs y crash reports estructurados (JSON en <instancia>\crashes\)
ibolo64 dev logs --tail 100 --follow
ibolo64 dev crashes --latest

# 6. Live Preview Studio (http://127.0.0.1:7070)
ibolo64 dev preview App.app --port 7070
ibolo64 dev preview _build\app\Payload\Sample.app --build-cmd "powershell -File tests\app\build.ps1"

# 7. Port forwarding TCP loopback (para Metro / Flutter VM Service)
ibolo64 dev forward 8081:8081

# 8. Firma / iCloud
ibolo64 dev sign App.ipa
ibolo64 dev auth
```

## ¿Hace falta iCloud / cuenta gratuita de Apple?

**No** para instalar, hacer Live Preview o depurar dentro de Density:
- `fwprep.exe install-app` firma ad-hoc automáticamente (team `SIDELOADED`) y añade entitlements necesarios para Keychain y LaunchServices.
- El flujo de autenticación iCloud/GrandSlam (`xtool auth`) solo es necesario si en el futuro se despliega en un **iPhone físico real por USB**.
- Los binarios compilados únicamente para `iPhoneSimulator` son rechazados explícitamente (`LC_BUILD_VERSION` platform `7` / `CFBundleSupportedPlatforms = iPhoneSimulator`), ya que Density ejecuta binarios `arm64 iPhoneOS` descifrados.

## Componentes añadidos

| Archivo | Función |
|---|---|
| `src/fwprep/installapp.go`, `signapp.go` | Soporte de `.app`, `.xcarchive` y detección de binarios `iPhoneSimulator` |
| `src/guest/devagent.m`, `scripts/build-devagent.ps1` | Daemon invitado ARM64 (compilado en Windows con `llvm-mingw` + stubs `.tbd`, sin SDK de Apple) |
| `src/devtools/gdbstub.h/.cpp` | Stub Darwin `gdb-remote` en `ikernel` (`127.0.0.1`), breakpoints en fetch JIT (`0xD4200000`) sin modificar memoria del guest |
| `src/devtools/crash_store.h/.cpp` | Persistencia de crash reports JSON en `<instancia>\crashes\` |
| `src/devtools/preview_server.h/.cpp` | Servidor HTTP local Live Preview (viewport interactivo PNG, logs, apps, crashes y botón Rebuild & Reload) |
| `src/devtools/watcher.h/.cpp` | Watcher de archivos con debounce para `--watch` y Live Preview |
| `src/devtools/port_forward.h/.cpp` | Relay TCP loopback (`127.0.0.1`) |
| `src/devtools/cli.h/.cpp` | Subcomandos `ibolo64 dev ...` con salida `--json` |
