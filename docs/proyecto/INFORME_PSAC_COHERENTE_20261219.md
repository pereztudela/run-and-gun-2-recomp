# Informe — PSAC K053936: estado incoherente en el render (causa raíz y fix) — 2026-12-19

## Síntoma

En la demo attract (2000–2900: "2 MONITORS INTERACTIVE PLAY AVAILABLE", GAME OVER,
jugadas de demo; y 5300–6000, segundo partido HOUSTON vs NEW YORK) la mitad superior
de pantalla mostraba el suelo de madera de la cancha donde MAME muestra la grada y la
cancha en vista ancha. El HUD, los sprites y los tilemaps K056832 iban bien.

## 1b — Validación del renderer PSAC con estado real de MAME 0.279 (HECHO)

- Script: `Temp/vibe/attract_20261219/psac_lib.py` (render offline del K053936GP,
  formas `pair`/`logical`/`bswap`/`pairbswap`, índice de línea `row+16`/`row+17`,
  direccionamiento lineal `offs = sy*2048 + sx` como `K053936GP_copyroz32clip`).
- Muestreo MAME (solo lectura, Lua `mame_psac_full.lua`): `mamepsac2/` (1995–2025),
  `mamepsac3/` (2140–2300), `mamepsac4/` (2110–2142). Cada frame: ctrl (E00000),
  lineRam (E60000), psacRam (F00000), pal (E80000) y pantalla L 386×224 BGRX.
- **Forma correcta = `pair`** (`gp[k] = logical[k^1]`, la vista u16 efectiva de los
  shares u32 big-endian de MAME) e **índice de línea = fila visible + 16**.
  Evidencia: estado de MAME 2133 (ctrl `2B78 B860`) renderizado offline coincide con
  el raw L de MAME 2134/2135: **65,84 % de píxeles exactos** sobre la máscara no negra
  del PSAC (el resto lo tapan sprites/tilemaps/sombras); con `logical`/`bswap`/
  `pairbswap` el render sale vacío o < 1 %; `row+17` cae de 59 % a 17 %.
- El raw L de MAME cambia en frames pares y muestra el estado programado en el frame
  impar anterior (raw 2134/2135 = estado 2133).
- **HECHO (correlación 1:1 de estado):** nuestro dump de chipram del frame interno 2098
  tiene ctrl `2B78 B860` = MAME 2133; el 2099 tiene `1CD8 D978` = MAME 2134.
  Emparejamiento: **nuestro frame interno N ↔ MAME N+35** en esta escena (2098↔2133).

## Causa raíz demostrada (HECHO)

Traza de escrituras de la CPU a E60000/E00000 (`CPS2RECOMP_GX4_PSACWRITE=2096,2100`,
log en `Temp/vibe/psacwrite/trace.log`):

- El juego programa la tabla K053936 en **dos pasadas que cruzan nuestro límite de
  fotograma** (kBlankingLine=240):
  - al principio del frame (líneas 241–244): cuerpo de la tabla, entradas 19..239
    (884 palabras) de la cámara X;
  - al final de la línea 240 (final del frame): entradas 16..18 + entrada 19 (w2,w3)
    y los 16 registros de control (E00000) de la cámara Y (la siguiente).
- El render se hace al final de `RunFrame` (después de `GxType4VBlank`), así que el
  estado **vivo** mezcla dos cámaras: ctrl de Y + cuerpo (19..239) de X. La imagen
  resultante (suelo de madera) era el resultado de esa mezcla.
- La tabla coherente de la cámara X existe exactamente en la línea 240 **antes** de
  ejecutar la CPU de esa línea: es lo que guarda el snapshot `rozCtrlShown` /
  `lineRamShown` / `psacRamShown`. Comparación con MAME 2133:
  - entradas 16..18 de nuestro frame 2098 = MAME 2133 (16/16 palabras);
  - entradas 19..239 de nuestro frame 2099 = MAME 2133 (884/884 palabras).
- En MAME el `frame_done` muestrea la tabla ya completa y coherente (2133 = cámara X
  entera), por eso MAME pinta la vista ancha y nosotros el suelo.

## Fix (Fuente/machine/machine.cpp, Machine::GxType4ScreenUpdate)

- Estado PSAC por defecto = snapshot de la línea 240 (`rozCtrlShown`, `lineRamShown`)
  más `psacRamShown` (mismo instante) en lugar del estado vivo; fallback al vivo si el
  snapshot aún no existe. No cambia la CPU, la temporización ni los dumps.
- Diagnóstico nuevo: `CPS2RECOMP_GX4_PSACWRITE=a,b` (entorno leído una vez) traza
  escrituras de E60000/E00000 entre los frames a y b.

## Medición antes/después contra MAME (raw L 2134/2135, mismo estado 2133)

| Medida | Antes (estado vivo) | Después (snapshot línea 240) |
|---|---|---|
| Render offline PSAC (estado reconstruido) vs raw L 2134, ec. exacta sobre máscara PSAC | 15,2 % (estado 2134) | **65,84 %** (= MAME 2133: 65,84 %) |
| PNG f_002100 vs raw L 2134: píxeles exactos (toda la pantalla) | 35,12 % | **58,40 %** |
| PNG f_002100 vs raw L 2134: MAE | 74,88 | **13,69** |
| PNG f_002100 vs raw L 2134: correlación de gris | -0,06 (vs 2142) | **0,895** |

Inspección visual: `Temp/vibe/psacfix_full/` (captura 6000 frames) — la demo completa
(2000–2900) y el segundo partido (5300–6000) muestran grada/cancha en vista ancha
coherente; frames 1600–1900, 3000–5200 siguen siendo **byte-idénticos** a la captura
anterior (sin regresión en título, logo Konami, DUNK SHOOT/RANKING).

## Reproducir

```
# Traza de escrituras PSAC (frame 2096-2100)
CPS2RECOMP_GX4_PSACWRITE=2096,2100 rungun2.exe --headless --frames 2102 ...
# Captura
CPS2RECOMP_SHOTRANGE=100,6000 rungun2.exe --headless --unthrottled --frames 6001 \
  --shot-every 100:shots/f_
# MAME (solo lectura)
RG2_OUTDIR=... RG2_FIRST=2110 RG2_LAST=2142 mame.exe rungun2 -video none -sound none \
  -nothrottle -seconds_to_run 60 -autoboot_script mame_psac_full.lua
# Comparación offline
python psac_lib.py (funciones render_psac / load_mame_state / load_mame_raw / load_our_dump)
```

## Pendiente / limitaciones

- El 41,6 % de píxeles no exactos frente a MAME 2134 son sombras (MAME usa el hack
  rushingheroes −80 cuantizado a 5 bits; nosotros −56 con los valores del juego, ya
  documentado) y diferencias de timing de sprites/overlays; no hay offset vertical
  global (la tasa de coincidencia por filas es uniforme).
- La alineación 1:1 por estado (ctrl PSAC) queda demostrada en la demo; extender la
  tabla frame our ↔ MAME al resto de escenas es el siguiente paso del punto 2.

---

## Segunda parte 2026-12-19 (sesión XI-c): medidas tareas 1-3, fix de muestreo PSAC y fix K055555 INPUT_ENABLES (título)

### 1. Tarea 1 — % exactos sobre máscara PSAC: vivo coherente vs offline (par alineado)

Par alineado por estado en la captura de 264 líneas: **snapshot S2099 (nuestro frame 2098)
== MAME state 2143** (ctrl 16/16, line 2048/2048, psac igual) y **raw L 2144 == raw L 2145**
(estado 2143). Medido con `Temp/vibe/psaclive/measure_task12.py` y `psac_lib.py`
(`variant='pair'`, `emode='mame_lit'`, máscara 85 632 px; `e_r+16` 86 016 px):

| Medida sobre máscara PSAC | Antes (lines264, muestreo 0x7FF) | Fix muestreo (psac_fix2) | Build nueva con gate (demo_gate_check) |
|---|---|---|---|
| Offline PSAC solo vs raw 2144 | 67,58 % | 67,58 % | 67,58 % |
| Vivo coherente vs raw 2144 | 53,28 % (MAE 17,24) | **95,66 %** (MAE 3,83) | **97,26 %** (MAE 1,79) |
| Vivo sobre off-visible (57 871 px) | 36,05 % | 98,74 % | **99,88 %** |
| Vivo sobre off-cubierto (27 761 px) | 89,20 % | 89,24 % | **91,80 %** |
| Vivo == offline en máscara | 24,66 % | 67,30 % | 68,08 % |
| Pantalla completa vs raw 2144 | 53,15 % | 95,33 % | 96,93 % |

- **Causa de la brecha vivo-offline (HECHO):** el exe muestreaba PSAC con máscara
  independiente `0x7FF` por eje; MAME usa `sx/sy & 0x1FFF` y dirección lineal
  `offs = sy*2048 + sx` (descarte `>= 2048*2048`), con acarreo de fila cuando sx sale de
  0..2047. Corregido en `Fuente/machine/machine.cpp` (`psacPixel` recibe `ux,uy` uint32 y
  aplica la fórmula de MAME; `drawPsacRow` pasa `ucx,ucy`).
- **Brecha explicada (HECHO):** el offline dibuja solo PSAC; el vivo incluye encima las
  demás capas. Sobre la máscara, vivo==offline en 68,08 % (coincide con el 67,58 %
  offline). En los píxeles de máscara no cubiertos por otras capas el PSAC vivo coincide
  con MAME en **99,88 %** (69 px de 57 871); el resto de la diferencia está en píxeles
  cubiertos por otras capas (91,80 %) y no es PSAC. **No queda brecha PSAC sin explicar.**
- **Nota sobre el 65,84 % histórico (HECHO):** no se reproduce con los datos y
  `psac_lib.py` actuales. State 2133 vs raw 2134/2135 da **63,28 %** (`mame_lit`) /
  63,00 % (`e_r+16`); state 2143 vs raw 2144/2145 da **67,58 %** / 67,29 %. La diferencia
  de 2,56 pp con el 65,84 % anotado en Paso 1b no se ha localizado (posible revisión
  intermedia de psac_lib o del par); el par vigente tras el fix de 264 líneas es
  2143/2144 y la conclusión (offline ~2/3 de la máscara, resto cubierto por otras capas)
  se mantiene. Queda como discrepancia documental, no como brecha de PSAC.

### 2. Tarea 2 — HUD/visarea dy=0 tras 264 líneas (build nueva, frame 2100 vs raw 2144)

Búsqueda dx,dy en ±4 sobre regiones HUD estáticas: **todas dan mejor dy=0 dx=0** y
coinciden con la medición de la build anterior:
`SCORE_caja_izq 1,0000` (n=3128), `SCORE_caja_der 1,0000` (3230), `SHOT_etiqueta 1,0000`
(1716), `OPPONENT_etiqueta 1,0000` (2064), `PHOENIX_texto 0,9694` (816), `ORLANDO_texto
0,8207` (792), `INSERT_COIN 0,6548` (924, parpadea). Frame completo: mejor dy=0 con
96,93 % exactos (dy=+1: 31,84 %). Sin cambio de recorte vertical al pasar 262→264.

### 3. Tarea 3 — snapshot línea 240/241 en partido jugable y menú/opciones

- **Partido jugable (`Temp/vibe/phase_match/`, película `play_match.mov`, frames
  3196–3204):** `CPS2RECOMP_GX4_PSACWRITE=3196,3204` muestra en cada frame el cuerpo
  (entradas 19..239, 884 palabras) en scanlines 241–244 y ctrl (15 palabras) +
  entradas 16..18 al final de la línea 240 (mismo patrón de dos pasadas que la demo).
  Dumps 3200/3201: live con saltos de cámara (fila 3 dsx +716, dsy +541 en 3200; fila 2
  −608,−574 en 3201); snapshot S3201 (ctrl/top de 3200 + body 3201) suave (filas 2–4
  dsx 16,16; dsy 0,0). Capturas 3200/3202 coherentes.
- **Menú/opciones (modo Test, `Temp/vibe/phase_menu/`, frames 1980–2010):** traza
  25 508 escrituras PSACWHITE con **v=0000 en las 25 508**; dumps 2000/2001 con ctrl,
  line y psac todo a cero. Live = snapshot = ceros: coherente (PSAC no dibuja en modo
  test). `--test-switch 1300:2500` entra en MAIN MENU (shots 2000/2002).

### 4. Fix nuevo — K055555 INPUT_ENABLES (causa raíz del título)

- **HECHO (causa raíz):** MAME `konamigx_mixer_draw` salta los sprites si
  `!(disp & K55_INP_OBJ)` y `gx_draw_basic_tilemaps` salta cada capa si
  `!BIT(disp, layer)`, con `disp = K055555_INPUT_ENABLES` (reg 45; bits 0..3 capas
  A..D, bit 4 `0x10` OBJ, bits 5/6 SUB1/SUB2). Nuestro renderer dibujaba sprites y las
  4 capas siempre. En la entrada del título reg45 = **0x0F** (sprites APAGADOS) y luego
  **0x03** (solo capas A,B): el «2» blanco de SHOW2TIME, que sigue en sprite RAM (7
  sprites, codes 0x4088/0x40A0/0x4090/0x4088/0x4080/0x4058/0x4070, zoom x 4,57), se
  dibujaba congelado encima del logo (51 148 px, 59,5 %, frames 1668–1840). En demo
  reg45 = 0x5D/0x5F (OBJ y SUB2 activos).
- **Corrección (`Fuente/machine/machine.cpp`, `GxType4ScreenUpdate`):** gate `disp =
  mixReg(45)` en las acciones del mixer: capas solo si `(disp >> layer)&1` (además de
  `diagLayerMask`); sprites sólidos/sombras solo si `disp & 0x10` (además de
  `diagNoSprites`). PSAC/SUB1 se mantiene como estaba (MAME lo dibuja siempre por
  rushingheroes_hack).
- **Validación título (HECHO):** captura densa `Temp/vibe/title_dense_fix3/` (1580–1920
  cada 4). Antes: `f_001700` vs MAME raw 1492 = 14,96 % exactos, MAE 140,51; máscara
  blanca 59,5 % constante 1668–1840. Después: blanco 0,0–0,6 % en 1648–1840; **18
  puntos de control (nuestros 1696–1900) son byte-idénticos al 100 %** a MAME frames
  1492–1642 (p. ej. 1696/1704–1712 == 1492, 1716 == 1512, 1732–1744 == 1542/1532,
  1748–1752 == 1552, 1776 == 1572, 1800/1804 == 1582, 1844–1900 == 1642); la secuencia
  de entrada coincide con MAME: jugador en negro → logo RUN/GUN → 2 → logo completo.
- **Efecto en el resto (HECHO):** captura completa `Temp/vibe/scenes_gate/` (6000
  frames + audio, SHA audio idéntico a `scenes_fix2`): 21/60 capturas cambian; mejoran
  título (1700/1800), segundo título (5000/5100/5200), 4600 (negro → cancha, 96,0 %
  exacto vs MAME 3402), 3300–3500 (logo Konami/DUNK SHOOT obsoleto → cancha) y demo
  (máscara 95,66 % → 97,26 %); frames estáticos 100–1300, 1900, 2900–3200, 4900
  permanecen byte-idénticos.
- **FINAL promovido:** `FINAL/rungun2.exe` SHA-256
  `ad4128920d53f1e032026624148119a3063ec3c65a6a96b9fe10c0349b82a18d` (4 452 497 B);
  backup `FINAL/rungun2_prev5_20261219.exe` (`4cc08dcc…c6715d5103`). Humo headless 100
  frames RC 0.

### 5. Punto 2 de la lista — alineación por escena (build nueva, captura scenes_gate)

Método: cada captura nuestra (cada 100 frames) contra los 699 raw L de MAME `mamefull`
(cada 10 frames) por MAE; resultado completo en `Temp/vibe/psaclive/alignment_gate.json`.
MAME muestrea cada 10 frames, así que en escenas animadas el mejor par es aproximado;
los estáticos son exactos y la alineación fina de la demo es por estado PSAC.

| Escena | Nuestro frame | MAME más cercano | Exactos / MAE |
|---|---|---|---|
| POST/RAM/EEPROM CHECK | 100–1300 | 12–1052 | 100,00 % / 0,00 |
| SHOWTIME (fundido) | 1400–1500 | 1192–1292 | ~19–25 % / MAE 0,9 |
| SHOWTIME blanco | 1580–1636 | 1372–1432 | 100 % en 1580,1596,1616,1636 |
| Entrada título | 1640–1804 | 1442–1582 | 95–100 % (18 checkpoints exactos) |
| Logo completo | 1900 | 1642–1712 | 100,00 % / 0,00 |
| Demo partido | 2000–2800 | 1772–2672 | dinámico; alineado por estado: our 2098 == MAME 2143, our 2099 == MAME 2144 |
| Logo Konami | 2900–3200 | 2702–2712 | 100,00 % / 0,00 |
| DUNK SHOOT / cancha | 3300–3500 | 3102–3342 | 57–84 % (fase demo, aprox.) |
| Segundo match/attract | 3600–4500 | 3402–4152 | 98–99,5 % en estáticos; 64–80 % en juego |
| Segundo título/logo | 4900–5200 | 1312/4802–4902 | 100 % en 4900,5100,5200 |
| Segundo partido | 5300–6000 | 5072–5992 | 62 % → 10–35 % (fase demo, aprox.) |

## Reproducir (segunda parte)

```
# Tarea 1/2: offline vs live sobre máscara + HUD dy
python Temp/vibe/psaclive/measure_task12.py   # (apuntar ndir a demo_gate_check para la build nueva)
# Alineación por escena
python Temp/vibe/psaclive/align_scenes.py     # (OURS=scenes_gate/shots)
# Capturas densas de título
CPS2RECOMP_SHOTRANGE=1580,1920 rungun2.exe --headless --frames 1922 --shot-every 4:shots/f_
# Gate: CPS2RECOMP_GX4_LAYER_MASK / CPS2RECOMP_GX4_NO_SPRITES siguen disponibles como diagnóstico
```
