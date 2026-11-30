# Diagnóstico: GameThread "dormindo" na Luta Livre (issue #5)

## Conclusão

A GameThread **não dorme durante a luta**. Os ~60% em `__futex_wait` vieram da
fase de intro/pré-luta (overlay `BTL` já ativo, VBlank a 60/s). Nessa fase
o jogo termina o quadro antes do VBlank e todas as threads guest ficam
bloqueadas, e `EeScheduler::waitForEvent` espera o prazo de host do próximo
VBlank. Essa espera é correta.

Na luta propriamente dita a GameThread fica **97–99% em CPU**, sem espera
mensurável. O VBlank cai porque os ciclos EE chegam ao prazo do VBlank mais
devagar que o tempo real. O limite é CPU, e o próximo passo é a issue #6.

Medição (build `5a63237`, `tools/battle_debug.sh replay --trace-fighters --max-frames 1200`,
`EDO_DIAG_WAIT=1 EDO_DIAG_GS=1`):

| Fase | Segundos | VBlank/s | Ocioso do scheduler | CPU GameThread | Atraso médio do VBlank |
| --- | --- | --- | --- | --- | --- |
| Intro / pré-luta | 41 | 60,0 | 59,9% (`idle_vblank`) | 30–55% | ~2 ms |
| Luta | 50 | 47,2 | 0,2% | 97–99% | ~63 ms (no teto de `kVBlankMaxCatchUp`) |

FPS apresentado na luta: ~26,5. O overshoot (prazo de espera ocioso além do
VBlank mais cedo) foi 0 em todo o run, então os prazos de alarme e timer não atrasam o
VBlank. Também não há espera no handoff GS → present: `fence_ms≈0,1`, e
nenhuma amostra de pilha caiu em mutex ou fence.

## Perfil da GameThread na luta (120 amostras `eu-stack`)

| Parte | % aprox. |
| --- | --- |
| VU1 nativo (`run_prog_*`; no `eu-stack` aparece como quadro folha sem símbolo sob `VU1Interpreter::run`) | ~18 |
| Microprogramas VU0 via `VCALLMSR`, **interpretados** | ~16 |
| paraLLEl-GS (`gif_transfer`, swizzle, flush, `packed_RGBAQ`) | ~15 |
| Código guest recompilado (folha) | ~11 |
| VIF1/DMA (`processVIF1Data`) | ~10 |
| IOP (`advanceIopEeCycles`, inclusive dentro de `waitForEvent`) | ~7 |
| Timers/ciclos | ~3 |

`[DEBUG-prof:vu1]` confirma que 100% das chamadas VU1 da luta usam o executor
nativo (`native=41705 interp=0`, ~355 ms/s). O executor nativo só cobre
`Unit::VU1`, então os microprogramas VU0 caem no interpretador.

Pontos quentes no guest (anotados no Ghidra):

- `FUN_00195aa0`: carrega matriz e vetores em VF e dispara VU0 por `VCALLMSR`.
  Tem 22 chamadores (`FUN_001903a0`, `FUN_00194530`, `0x3A4xxx`–`0x3B6xxx`).
- `FUN_00107a20`: kick da lista de render (VIF1 chain, `CHCR=0x145`). A escrita
  em `CHCR` processa VIF1 → VU1 → GS de forma síncrona dentro de `Store32`, o
  que soma ~55% da GameThread.

## Como reproduzir

```bash
# Resumo por segundo do tempo dormido por motivo (somente com o overlay BTL ativo)
EDO_DIAG_WAIT=1 EDO_DIAG_GS=1 tools/battle_debug.sh replay --trace-fighters --max-frames 1200 --timeout 150
grep '\[edo-diag:wait\]' .cache/battle-debug/run.log

# Amostragem de pilha da GameThread com yama ptrace_scope=1 (sem sudo)
EDO_ALLOW_PTRACE=1 tools/battle_debug.sh replay ... &
eu-stack -p "$(pgrep -x edo-tensei)" -n 40
```

Campos de `[edo-diag:wait]`:

- `t`: `steady_clock` em segundos, para correlacionar com amostradores externos.
- `vblank/s`: VBlanks processados no último segundo.
- `late_avg_ms` / `late_max_ms`: atraso do `VBlankStart` em relação ao prazo de host.
- `overshoot_ms`: quanto o prazo escolhido por `waitForEvent` passou do VBlank mais cedo.
- `idle_vblank`, `idle_alarm`, `idle_timer`, `idle_other`, `idle_forever`: espera ociosa
  em `waitForEvent`, classificada pelo prazo que a acorda (`ms/chamadas`).
- `pacing`: espera em `processDueDeadlines`, quando o ciclo do evento já chegou e o
  prazo de host ainda não.

A linha do tempo em `t` separa as fases. Atraso abaixo de 20 ms indica intro ou
menu, e atraso no teto (~63 ms) indica a luta limitada por CPU.
