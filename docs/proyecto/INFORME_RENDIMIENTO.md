# INFORME_RENDIMIENTO.md — Fase de rendimiento v2 (sesión Vibe VII)

Fecha: 16/12/2026. Objetivo del plan (Claude): ≤17 ms/frame. Estado: **OBJETIVO SUPERADO
DE SOBRA** (headless ~2 ms/frame emulación; ventana 600 frames en 11 s ≈ 55 fps reales).

## HECHO (medido)

### Diagnóstico previo (perfil por secciones, 300 frames headless)
- main 68020 ≈ 380-590 ms/frame (80 %), sonido (68k+DSP) ≈ 75-110 ms, renderer ≈ 1-3 ms.
- ~1 µs por ciclo de intérprete: 50-300x peor de lo razonable.

### Causa raíz (R1): getenv() por instrucción
`ExecuteOne()` en `machine/m68k.h` (compartido por el 68020 principal, el 68000 de
sonido y los boards invitados) hacía 9 llamadas `getenv()` **por instrucción**
(GX4_TRACE ×7, GX4_HTRACE ×2); `TakeInterrupt()`/`Exception()`/DBcc fast-path otras.
En Windows cada `getenv` recorre el bloque de entorno (~1-3 µs): a ~570k instr/frame
equivale a 0,4-1,7 s/frame. Eso era la lentitud "patológica" completa.

Fix: `struct Gx4HotFlags` + `Gx4Hot()` en `machine/m68k.h` (cachea GX4_TRACE,
GX4_HTRACE, NO_DBRA_FAST, GX4_VTRACE, GX4_TRACEFRAME una sola vez). Reemplazados:
- `machine/m68k.h` ExecuteOne (9) y `machine/m68k.cpp` (TakeInterrupt, Exception, DBcc).
- `machine/machine.cpp`: 22 × GX4_TRACE, todos los GX4_VTRACE, HTRACE irq1-raise,
  TRACEFRAME en `RunLine` (~4 getenv/línea × 262 líneas/frame) y ~10 getenv/llamada en
  `RunSound`, el write-watch de work RAM (Cada escritura C00000-C1FFFF).
Bandera de compilación descartada: todo el build ya usaba `-O3 -DNDEBUG`.

### Validación R0 (red de seguridad)
- Baseline (exe pre-fix, `Temp/vibe/baseline/`): 600 frames headless con `--hash-log`,
  eeprom fresca copiada por corrida. Hash final frame 600: `5712fe8d`.
- Exe nuevo (post-fix): 600 frames → **600/600 hashes idénticos** (diff vacío).
- `StateHash` (port/main.cpp:1553) cubre registros CPU + ciclos + work/video/object RAM +
  estado de sonido + cpsA/cpsB + imagen: cualquier cambio de fidelidad rompería el hash.
- Golden nuevo para fases futuras: `Temp/vibe/baseline/golden2000.txt` (2000 frames,
  frame 600 coincide con el baseline; frame 1000 `76be7fe4`, frame 2000 `6e1ab13b`).

### Resultado medido tras el fix (mismo entorno, 600 frames headless)
| Métrica | Antes | Después |
|---|---|---|
| main 68020 | 405-587 ms/frame | **0,6-1,6 ms/frame** (~300x) |
| sonido 68k+DSP | 94-109 ms/frame | **1,3-1,8 ms/frame** (~60x) |
| total 600 frames headless | >300 s (no cabía) | **<45 s** |
| 600 frames EN VENTANA | ~5 min al título (usuario) | **11 s (≈55 fps)** |

La anomalía histórica (GX4_TRACE=1 medía MÁS fps que sin él) queda explicada: con
trace activo el coste de getenv era el mismo, pero fprintf reducía llamadas por
instrucción… no reproducible ya; el coste de trace ahora es solo el fprintf real.

## R2 — Pipeline de traducción (documentado, no ejecutado)
- `tools/recomp.py` (507 líneas) + `tools/m68k.py` (925): descubrimiento desde vector
  de reset + entries; sigue ramas fijas, llamadas y el idiom de tablas de salto
  `jmp T(pc,dN.w)` (recomp.py:27-50).
- Traducidos: MOVEM, MOVEC (rc≤7/sel≤7), MULU/MULS 16-bit, bit ops btst/bchg/bclr/bset,
  shifts, abcd/sbcd, exg, MOVE16 no. Al intérprete: DIVU/DIVS, rte/rtr, trap, stop,
  trapv, chk, nbcd, tas, `move sr,ea`, `ori/andi/eori #,sr` (m68k.py:284-712).
- NO cubierto (caen a NotCode → bloque `?` para el intérprete): bitfields (bf*),
  CHK2/CMP2, CAS/CAS2, PACK/UNPK, MULS.L/MULU.L/DIVx.L 32-bit. Riesgo menor de
  mis-decode de CHK2 como bchg (no confirmado que el juego lo use).
- Ciclos: por instrucción desde tablas + refetch de bus por bloque
  (`c.cycles += c.busWait * fetched`, recomp.py emit_routine).
- IRQ: solo donde empieza un bloque o al salir de rutina (+44 ciclos), recomp.cpp:522.
- Código no grabado: `NotHere` → **abort()** (recomp.cpp:61). El nativo no cae al
  intérprete: un salto indirecto a un sitio sin decodificar tumba el exe.
- Validación incorporada: `Mode::Check` (nativo en paralelo al intérprete, comparando
  escrituras bloque a bloque; requiere target check) y `Mode::Blocks` (intérprete
  bloque a bloque, oráculo ciclo a ciclo).

## R3/R4 — DECISIÓN: no necesarios para el objetivo
Con la emulación a ~2 ms/frame, el objetivo de 17 ms está superado sin traducción
nativa. R3 (nativo) aporta poco y arriesga aborts de `NotHere`; R4 (DSP) ya está a
1,3-1,8 ms/frame. La grabación de entries (--record-entries, 4200 frames) sigue en
curso y se conserva en `Temp/vibe/entries_rec.txt` por si se quiere reabrir R3.

## R5 — Ventana y presentación
- El mensaje `--video gpu: the graphics' upload: Failed to bind memory for buffer!`
  se reproduce en ventana: es del backend **Vulkan** de SDL (SDL_gpu_vulkan.c,
  VULKAN_INTERNAL_BindMemoryForBuffer) al crear el transfer buffer de ~32 MB de los
  ROMs de gráficos (gpu_picture.cpp:173) DESPUÉS de crear el dispositivo OK.
- Equipo: AMD Radeon RX 6600, driver propietario 26.11.2, Vulkan 1.4 — el fallo no es
  falta de memoria (8 GB) ni dispositivo equivocado (el log lo confirma).
- SDL3.dll (MSYS2 ucrt64, 3.4.20) está compilado **sin backend D3D12**
  (`SDL_GPU_DRIVER=d3d12` → "unsupported"), así que no hay alternativa de backend.
- Headless con `--video gpu` NO reproduce el fallo (driver offscreen = ICD software).
- Workarounds probados sin éxito: `SDL_GPU_DRIVER=vulkan` (ya era el elegido),
  `d3d12` (no compilado). Queda abierto: o SDL más nueva con el backend D3D12, o
  investigar el VkResult exacto (SDL 3.4.20 no lo imprime).
- IMPACTO REAL: solo pierde la aceleración del dibujado del juego; la presentación
  de la imagen sigue saliendo por GPU (Presenter abre su dispositivo OK) y el
  dibujado por CPU cuesta ~2,9 ms/frame. **600 frames en ventana = 11 s ≈ 55 fps.**
  El rendimiento ya no depende de arreglar esto.

## Cambios en el árbol (todos validados con hashes idénticos)
- `machine/m68k.h`: Gx4HotFlags + Gx4Hot() (cache de flags de diagnóstico por env).
- `machine/m68k.cpp`: getenv → Gx4Hot() (TakeInterrupt, Exception, DBcc).
- `machine/machine.cpp`: getenv → Gx4Hot() (RunLine, RunSound, WriteGxType4 watch,
  GxType4ScreenUpdate, MMIO writers).
- Binario nuevo: `Fuente/build/rungun2_new.exe` (enlazado a parte porque la grabación
  mantenía rungun2.exe bloqueado). PENDIENTE: renombrar a rungun2.exe cuando no haya
  procesos activos, o `ninja rungun2.exe` directamente.

## Pendientes heredados (NO reabiertos, según instrucciones)
- Recorte vertical de 16 filas.
- Comparación de color.
- (Nuevo, cosmético) Fallo Vulkan "Failed to bind memory for buffer" en ventana —
  sin impacto en rendimiento con el fix de R1.

## Cómo repetir las mediciones
```
cd Temp/vibe/baseline
cp ../eeprom_par.bin eeprom_X.bin
CPS2RECOMP_FRAMEPROFILE=1 ./rungun2.exe --rom "<ruta a tu rom>/rungun2" \
  --eeprom eeprom_X.bin --headless --frames 600 --hash-log nuevo.txt 2> nuevo.log
diff <(cut -d' ' -f2 old600.txt) <(cut -d' ' -f2 nuevo.txt)   # debe ser vacío
```
