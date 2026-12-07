WINDOWS BINARIES (cross-compiled from macOS via mingw-w64, static-linked)

hexudon_rest.exe — live match client
  Requires: curl.exe in PATH (Windows 10 1803+ ships it)
  Setup: create .env next to the exe (or run from repo root):
    HEXUDON_API_BASE=https://hexudon.hairbui76.id.vn
    HEXUDON_TOKEN=<your-jwt>
    HEXUDON_GAME_ID=<board-uuid>
  Run:  .\hexudon_rest.exe
  Multi-instance: set $env:HEXUDON_GAME_ID per PowerShell window.

bench5.exe — offline benchmark/A/B engine (stdin testgame format)
  Usage: type map.txt | .\bench5.exe new 50 3 10

P/E-core QoS active (SetThreadIdealProcessor hints for SA/beam workers).
Env knobs identical to the mac/linux build (see .env.example).
