# `edo-tensei`

Recompilação estática nativa de *Naruto Shippuden: Ultimate Ninja 5* (PAL `SLES_556.05`) sobre `PS2Recomp` + `paraLLEl-GS`.

## Build e fluxo de edição

```bash
cmake --build build --target edo-tensei
```

- **Rebuild rápido (~8–15s):** concentre edições nos `.cpp` já existentes em `runtime/` (`runtime/overrides/edo_overrides.cpp`, `runtime/debug/battle_debugger.{h,cpp}`, `runtime/parallel_gs/edo_parallel_gs.cpp`) ou em `ps2_debug_panel.cpp`. Criar novos `.cpp` em `runtime/` dispara `CONFIGURE_DEPENDS` (~3,5 min).
- **Headers no PCH:** coloque probes e diagnósticos nos `.cpp` de `runtime/` em vez de `external/PS2Recomp/ps2xRuntime/include/ps2_runtime_macros.h` ou `ps2_runtime.h` (ambos estão no PCH e recompilam ~4500 TUs).
- **Microprogramas VU0/VU1 nativos:** para adicionar ou iterar microprogramas sem recompilar `generated/vu1_recompiled.cpp`, gere um `.inc` via `tools/gen_vu1_native.py` e inclua em `runtime/overrides/edo_vu0_native.inc` (registrado em `ps2_vu1_register_native_executor`, que aceita múltiplos executores).
- **Patches upstream:** salve toda alteração definitiva em `external/PS2Recomp/` como patch numerado em `patches/ps2recomp/`.
- **GS assíncrono:** o sink `paraLLEl-GS` processa pacotes GIF e scanouts em worker thread dedicada; use `EDO_GS_SYNC=1` para isolar regressões em modo síncrono.

## Referências (ler sob demanda)

- [`docs/battle-debugger.md`](docs/battle-debugger.md) — ler ao depurar lutas (`BTL.BIN`), câmera, colisão, `P1`/`P2`, soft-float, dumps de RDRAM, regressões ou benchmarks de FPS via `tools/battle_debug.sh` (painel ImGui em `F2`, Runtime Debugger em `F1`).
- [`docs/diagnostico-luta-livre.md`](docs/diagnostico-luta-livre.md) — ler ao investigar boot até a Luta Livre (`tools/luta_livre.sh`), IOP/SPU2, MMI (`PHMADH`) ou reserva de `sbrk`.
- [`docs/diagnostico-tela-preta-camera-batalha.md`](docs/diagnostico-tela-preta-camera-batalha.md) — ler ao investigar câmera 3D corrompida, `atan2` ou divergências de soft-float `double` em batalha.
- [`docs/diagnostico-espera-gamethread-batalha.md`](docs/diagnostico-espera-gamethread-batalha.md) — ler ao investigar gargalos de CPU/FPS na batalha, espera do scheduler (`EDO_DIAG_WAIT=1`) ou amostragem de pilha com `eu-stack` (`EDO_ALLOW_PTRACE=1`).
