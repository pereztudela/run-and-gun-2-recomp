# INFORME_CONTROLES.md — Validación completa de controles P1-P4 (sesión XII-d, 2026-12-17)

## Objetivo

Verificar que las entradas de los cuatro jugadores llegan al jugador correcto durante
gameplay real, contrastando el mapeo GX4 de la recompilación con MAME 0.279, y corregir
cualquier discrepancia demostrada.

---

## 1. Auditoría estática: nuestro mapeo vs MAME 0.279

### MAME (konamigx.cpp master, puerto `type3` usado por rungun2 = `common` + modify SYSTEM_DSW)

- Mapa: `map(0xd5c000, 0xd5c003).portr("INPUTS")` (líneas 822/911),
  `map(0xd5e000, 0xd5e003).portr("SERVICE")` (823/912),
  `map(0xd5a000, 0xd5a003).portr("SYSTEM_DSW")`.
- Puerto `INPUTS` (32 bits): P4 = bits 0-7, P3 = 8-15, P2 = 16-23, P1 = 24-31. Cada jugador,
  orden KONAMI8 activo-bajo: bit0 Left, 1 Right, 2 Up, 3 Down, 4 B1, 5 B2, 6 B3, 7 Start.
- Puerto `SERVICE` (32 bits): solo bits 24-31 definidos; bit 27 (`0x08000000`) = test/service
  (`PORT_SERVICE_NO_TOGGLE`). Los bits no definidos del puerto leen 0 en MAME.
- Puerto `SYSTEM_DSW`: bits 0-7 = eeprom do (activo-alta) + `gx_rdport1_3_r` (>>1);
  bits 8-15 = COIN1..4 / SERVICE1..4 (activo-bajo); bits 16-31 = DIPs.

### Nuestro motor (Fuente/machine/machine.cpp, handler GX4 ~4461-4490)

- `D5C000` = P1 (byte alto) / P2 (byte bajo); `D5C002` = P3 (alto) / P4 (bajo);
  `packPlayer` con el mismo orden KONAMI8, invertido (~).
- `D5E000` = 0xFF00 (test limpia 0x0800); `D5A000` = DIPs; `D5A002` = coins/service alto +
  rdport1_3/eeprom bajo.

### Equivalencia demostrada

El juego **solo lee por byte** (desensamblado de todas las referencias del programa en
`Documentacion/salidas/maincpu.bin`):

- D5C0xx: 0x205B06-0x205B3C, 0x205B44-0x205BAC, 0x205BE8-0x205C50 (rutinas de entrada con
  `MOVE.B $00D5C0xx, D7`), 0x24D806/0x24D84A/0x24D89C (POST: `MOVE.B` + `ANDI.B #0x10`).
- En MAME, un byte del puerto de 32 bits big-endian: D5C000 = bits 24-31 = P1,
  D5C001 = P2, D5C002 = P3, D5C003 = P4 (coincide con el comentario del fuente de MAME
  "d5c000: player 1 inputs (RDPORT2)").
- En nuestro motor, `Machine::Read8` (machine.cpp:3701) toma el byte alto en dirección par y
  el bajo en impar → bytes D5C000/1/2/3 = P1/P2/P3/P4. **Idéntico a MAME.**
- Lecturas word/long también equivalentes (misma composición big-endian), aunque el juego no
  las usa para INPUTS.
- D5A000/D5A002/D5A003: equivalentes byte a byte (verificados los sitios 0x202E62, 0x204FA0,
  0x205976, 0x24D830).

## 2. Discrepancia encontrada y corregida (HECHO)

`D5E002` devolvía `0xFFFF`; MAME devuelve `0x0000` (bits 0-15 del puerto SERVICE no definidos
leen 0). El juego los word-lee en 0x24E5BC (`MOVE.W $00D5E002, D6`, rutina de entrada 0x24E582)
junto con `D5E000` (0x24E5B6), los invierte (`NOT.W`) y los guarda en structs de entrada por
contexto A/B (offsets +0x1102..+0x1116 del puntero base). Corregido a `0x0000` con comentario.

El test switch: el juego lo comprueba como **bit 3 del byte D5E000** (bit 27 del puerto) en
0x40E, 0x204398, 0x20458E, 0x2045AC, 0x24E7FA, 0x24E914 (`BTST #3` / `NOT.B`+`ANDI.B #8`) —
nuestro byte D5E000 = 0xFF/0xF7 coincide.

## 3. Validación dinámica en partido real (HECHO)

Instrumentación: flag `CPS2RECOMP_GX4_INPUTTRACE` (Gx4HotFlags, sin getenv en ruta caliente)
que registra cada lectura de D5C000/D5C002/D5E000 con valor, frame y `players[]` crudo.

Película `Temp/vibe/input_audit/input_p1234.mov`: línea temporal de `play_match.mov` (P1 llega
al partido, ~frame 3050) + P2 coin/start (3700/3800) + P2 direcciones y botones (3900-4030) +
P3/P4 coin/start (4100/4200) + P3 Left y P4 Right simultáneos (4300-4330) + P3 B1 y P4 B2
simultáneos (4360-4380, liberación en 4380).

Resultados (traza `input_audit/p1234_trace2.err`):

- P1: Start 0x7FFF, Left/Right/Up 0xFEFF/0xFDFF/0xFBFF, B1 0xEFFF, B2 0xDFFF — solo byte alto.
- P2: Start 0xFF7F, Right 0xFFFE, Up 0xFFFB, B1 0xFFEF — solo byte bajo de D5C000. D5C002
  permanece 0xFFFF durante toda la ventana P2: **sin cruces**.
- P3/P4: D5C000 permanece 0xFFFF; D5C002: Start3+Start4 = 0x7F7F, P3 Left + P4 Right = 0xFEFD,
  P3 B1 + P4 B2 = 0xEFDF — **direcciones opuestas simultáneas independientes**.
- D5E000 = 0xFF00 constante (coincide con la palabra SERVICE de MAME).

Nivel de juego (volcados `gx4_workram_end_4315/4370/4380/4381/4382.bin`):

- El juego mantiene structs por jugador (tabla de punteros en C12F68-74 → C12Dxx o C02Dxx
  según contexto; rutina 0x205CA0): entrada actual +0x10, previa +0x11, pulsación nueva +0x14,
  liberación +0x15, temporizador de dirección +0x16.
- Pulsaciones y **liberaciones** correctas: al soltar en 4380, S*+0x15 = 0x10/0x20 (bits
  liberados) con cur=0, prv=valor mantenido; todo vuelve a 0 en 4382.
- Join de P2: coin2+start2 → menú "PLEASE SELECT GAME TYPE" (captura `p4004100.png`), igual
  que en MAME (`snap/p234test/f04320.png`).

## 4. Contraste directo con MAME (HECHO)

Script `Temp/vibe/mame/p234test.lua` (MAME 0.279, Lua): misma línea temporal, inyección por
campos (`Coin 2`, `2 Players Start`, `P3 Left`, `P4 Right`, `P3 Button 1`, `P4 Button 2`) y
lectura del puerto `:INPUTS` cada frame en las ventanas de interés:

| Entradas inyectadas | MAME `INPUTS` | Nuestro motor (composición equivalente) |
|---|---|---|
| P3 Left + P4 Right | `0xFFFFFEFD` | `0xFFFFFEFD` |
| P3 B1 + P4 B2 | `0xFFFFEFDF` | `0xFFFFEFDF` |
| 2P Start | `0xFF7FFFFF` | byte D5C001 = 0x7F (bit 7) |

**Bit-exacto.** Log: `Temp/vibe/mame/p234test/inj.log`.

## 5. ¿Cuatro jugadores en un monitor? (resuelto con evidencia)

**No.** Con una pantalla, RnG2 admite 2 jugadores humanos como máximo:

1. El menú tras el join de P2 solo ofrece "PLAY vs CPU TEAM" y "PLAY HEAD TO HEAD" (ambos de
   2 humanos en la misma pantalla). Sin opción 4P en 1 pantalla.
2. El código de entrada tiene dos rutinas: directa (0x205AF6: D5C000→struct P1,
   D5C001→struct P2) e intercambiada (0x205B44: D5C002→struct P1, D5C003→struct P2). El mapa
   intercambiado es el del **monitor B**: cada pantalla aloja a sus 2 jugadores (sus propios
   "P1/P2"). Coherente con las tablas DMA de K002204 adaptadas por `C10001` (main/sub) y con
   el comentario de MAME "if on 3P/4P mode inputs are re-routed (ignore it for now)".
3. El 4P humano (2v2) corresponde al modo de **2 pantallas** (DIP SW1:4): P1/P2 en el monitor
   A (carriles D5C000/001) y P3/P4 en el B (D5C002/003).

Consecuencia para el proyecto: para la presentación de una sola pantalla, P1/P2 bastan y
están validados de extremo a extremo. P3/P4 quedan validados a nivel hardware y en los
structs del juego; su incorporación a una partida solo tiene sentido en el modo dual-monitor,
fuera del objetivo actual.

## 6. Estado por componente

| Componente | Estado | Evidencia |
|---|---|---|
| Mapeo INPUTS D5C000-3 | Bit-exacto vs MAME (byte/word/long) | Desensamblado de sitios + traza |
| P1 (direcciones, B1-B3, Start) | Validado en partido real | Traza + capturas de sesiones previas |
| P2 (Coin, Start, direcciones, botones) | Validado: join + menú de tipo de juego | `p4004100.png`, `f04320.png` (MAME) |
| P3/P4 (Coin, Start, direcciones, botones) | Validado a nivel hardware y structs del juego | Traza 0x7F7F/0xFEFD/0xEFDF + RAM dumps |
| Cruces entre jugadores | Ninguno (direcciones opuestas simultáneas independientes) | Traza + structs |
| Pulsación y liberación | Edges +0x14/+0x15 correctos | `gx4_workram_end_4380-4382.bin` |
| D5E002 | Corregido: 0x0000 (antes 0xFFFF) | Rutina 0x24E582 del juego; MAME |
| Test switch (bit 3 byte D5E000) | Equivalente | Sitios 0x40E, 0x204398, 0x24E7FA, 0x24E914 |
| 4P en 1 monitor | No existe en el juego; 2 pantallas para 4P | Menú + rutina intercambiada + DIP SW1:4 |

## 7. Limitaciones y pendiente

- No se ha jugado una partida 2P completa hasta el final (el menú de tipo de juego queda sin
  navegar en esta sesión); la partida 1P completa ya estaba validada en sesiones previas.
- El join de P3/P4 en modo 2 pantallas no se ejercita (fuera de objetivo; no hay presentación
  dual).
- El test switch solo está validado por lectura de código (el juego entra en modo Test con
  F2/service; no se ejecutó el menú Test en esta sesión).

## 8. Artefactos

- Película: `Temp/vibe/input_audit/input_p1234.mov`
- Trazas: `Temp/vibe/input_audit/input_trace.err`, `p1234_trace.err`, `p1234_trace2.err`
- Volcados: `Fuente/build/gx4_workram_end_{4315,4370,4380,4381,4382}.bin`
- Capturas: `Temp/vibe/input_audit/p4003*.png`, `p40041*.png`
- MAME: `Temp/vibe/mame/p234test.lua`, `Temp/vibe/mame/p234test/inj.log`,
  `Temp/vibe/mame/snap/p234test/*.png`
- Build: `Fuente/build/rungun2.exe` (con fix D5E002 y traza de entrada)
