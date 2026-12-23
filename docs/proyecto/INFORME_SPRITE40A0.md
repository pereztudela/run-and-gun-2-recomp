# INFORME_SPRITE40A0 — Sprite beige en partido (banco de sprites K055673)

**Estado: RESUELTO y validado (2026-12-17).** Ver evidencias en §5.

## 1. Síntoma

En partido real (`play_match.mov`), en `match_003800.png` y `match_004000.png`,
un sprite de jugador se renderiza como bloques beige planos. En attract el
mismo tipo de escenas se veía bien. MAME 0.279 renderiza siempre correcto.

## 2. Modelo real de MAME 0.279 (fuentes, verificadas)

Descargadas de `mamedev/mame` master (`konamigx.cpp`, `konamigx_v.cpp`,
`k053246_k053247_k055673.cpp/.h`):

1. **vrcbk (banco de código de sprite)**: `type2_sprite_callback`
   (`konamigx_v.cpp:99-116`) hace `code = m_k053247_vrcbk[num>>14] | (num & 0x3fff)`.
   `m_k053247_vrcbk[]` se llena en `konamigx_precache_registers()`
   (`konamigx_v.cpp:21-34`) desde los registros OBJSET2:
   - `vrcbk[0/1]` desde `k053247_read_register(0x8/2)` = **D4A018**
     (`vrcbk[1] = (reg & 0x0f00) << 6`).
   - `vrcbk[2/3]` desde `0xa/2` = **D4A01A**.
   - `opset` desde `0xc/2` = **D4A01C**.
   El precache se hace **una vez por render**, es decir, con los valores
   **vivos en el instante del render**.

2. **Mitad de sprite RAM mostrada (H0/H1)**: NO la elige D4A018. La elige
   **E40000 bit 0** (`type3_bank_w`, `konamigx_v.cpp:997-1008`):
   `alt_bank = m_type3_spriteram_bank || ...; start_addr = alt_bank ? 0x800 : 0`.

3. **Escrituras del juego** (taps MAME, `Temp/vibe/mame/tap2/`):
   - `pc=20369E` escribe D4A018←0x07-class en la **línea 5 del periodo impar**.
   - `pc=203778` escribe D4A018←0x01 en la **línea 245 del periodo par**.
   - Burst H0 (2048 palabras) en el vblank del periodo impar (247+) con 0x07 vivo.
   - MAME renderiza el monitor A (fresh) en la **línea 240 del periodo par**,
     es decir **ANTES** de la escritura de la línea 245 de ese mismo periodo:
     el banco vivo en el render es 0x07 → `vrcbk[1]=0x1C000`.
     Empíricamente: `full_bank07.png` (reg12=0x0700) cuadra con MAME f06102.

## 3. Por qué fallaba nuestro motor

Nuestro render presentado ocurre en la **línea 240 del periodo impar**
(un periodo después del instante de render de MAME, desfase de paridad ya
documentado). En ese instante el banco vivo ya es el **0x01** escrito en la
línea 245 del periodo par anterior → `vrcbk[1]=0x4000` → código `0x40A0`-class
se resuelve en el banco 0x4000 (tiles planos beige).

Historial de intentos (todos insuficientes):
- Latch en línea 240 (`spriteRegsDisplay`, mismo instante): no cambia nada, el
  valor vivo en 3799:240 ya es 0100.
- Latch por escritura de sprite RAM (`spriteRegsUpload`, Gemini): en nuestro
  motor el burst H0 ocurre con 0100 vivo de principio a fin (el juego escribe
  0400 justo DESPUÉS del burst, pc=20369E en scan 5), por lo que el latch
  captura 0100 → sin efecto (`sprdbg7.log`).

## 4. Fix implementado

**Semántica correcta: el render presentado usa los bancos vivos en la línea
240 del periodo ANTERIOR** (equivalente exacto al instante de render de MAME).

- `Fuente/machine/machine.h`: sustituido `spriteRegsUpload[2][3]` y los campos
  de diagnóstico por `uint16_t spriteRegsPrev[0x10]`.
- `Fuente/machine/machine.cpp` (latch, scanline 240): roll de snapshots —
  `spriteRegsDisplay → spriteRegsPrev`, luego `spriteRegs → spriteRegsDisplay`.
- `Fuente/machine/machine.cpp` (render `GxType4ScreenUpdate`): `reg4/reg5/opset`
  provienen de `spriteRegsPrev[12/13/14]`. La selección de mitad se mantiene por
  `psacBank` bit 0 (E40000), fiel a MAME.
- Eliminado el latch por escritura del handler de sprite RAM (no tenía efecto).

## 5. Validación

| Prueba | Resultado |
|---|---|
| Repro partido 3810 frames (`play_match.mov`) | `shot_003800.png` DIFIERE de `match_003800.png`; blob beige sustituido por el jugador correcto (camiseta blanca "26"). SPRDBG: `prevReg12=0400` en los periodos presentados |
| Frame 4000 (`--frames 4010`) | `shot_004000.png`: jugador "33" rojo correcto; diff bbox (196,94)-(270,201) = exactamente la zona del antiguo blob |
| Regresión attract 6000 frames (`attract_regfix/`) | 35/60 capturas idénticas byte a byte; 25 difieren SOLO en HUD de sprites: el reloj del demo que el build anterior mostraba **congelado en "50:30"** ahora cuenta atrás (01:43→01:30), y el texto de POST "220/M OK" (sprite) ahora se dibuja |
| Referencia MAME del reloj del demo | `mame/snap/matchtest/f01900..2400`: cuenta atrás 01:37→01:21. El comportamiento nuevo es el fiel; el congelado era un bug latente del latch de subida |
| Compilación | `ninja rungun2.exe` RC 0 |

Nota sobre el reloj del demo: el desfase de ~9 s del valor absoluto entre
nuestro attract y MAME (01:36 vs 01:27 en f2200) es el desfase temporal inicial
de POST ya documentado (sesión IX), no un defecto de este fix.

## 6. Conclusión

La incidencia del sprite beige en partido está cerrada. El modelo final es el
de MAME: **vrcbk = OBJSET2 vivo en el instante de render de MAME**, que en
nuestro pipeline (un periodo de desfase) equivale al snapshot de línea 240 del
periodo anterior; **mitad de lista = E40000 bit 0**. Quedan como referencia el
análisis de MiSTer/MAME kludges en `ANALISIS_GX4_MAME_KLUDGES_GEMINI.md`.
