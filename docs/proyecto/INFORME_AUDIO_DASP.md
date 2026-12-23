# INFORME_AUDIO_DASP — Ruta auxiliar TMS57002 en RnG2

**Estado: AUDITADA, CORREGIDA (1 fix) y VALIDADA (2026-12-17).**

## 1. Alcance

Auditar la ruta de audio auxiliar del TMS57002 DASP integrada en la sesión XI
(Gemini): conexión de los dos K054539 a `si[0..3]`, ejecución del DSP y mezcla
de `so[0..3]` en la salida estéreo, contrastándola con MAME 0.279 y validando
señal, sincronía y ausencia de defectos.

## 2. Modelo de MAME (fuentes master verificadas)

- `konamigx.cpp:1514-1533` (rutas): DASP `so0/so2 → speaker L @0.3`,
  `so1/so3 → speaker R @0.3`; `k054539_1 ch0/ch1 → dasp si0/si1 @0.5` y
  `k054539_2 ch0/ch1 → dasp si2/si3 @0.5`; ambos 54539 además directo al
  speaker a 1.0. TMS57002 a `MASTER_CLOCK/2` (12 MHz).
- `tms57002.cpp:923-941` (`sound_stream_update`): una muestra por update,
  `in_scale = 32768 * (st0 & ST0_SIM ? 256 : 1)`, `si[i] = s32(in*in_scale) & 0xffffff`;
  salida `so[i]<<8 / 2^31`. Es decir, **el escalado de entrada <<8 solo aplica
  si el programa del DSP activa el bit ST0_SIM**.
- Puerto de host (`konamigx.cpp:922-940`): estado `0x500000` =
  `dready<<2 | pc0<<1 | empty`; control `0x500001` = pload(bit2)/cload(bit3)/
  reset(bit4, activo a baja) + clear de IRQ2 del 68k de sonido con bit0=0;
  datos `0x300001`.

## 3. Nuestra implementación (auditada, `Fuente\machine\machine.cpp`)

- `SynthesizeK054539(..., dasp)`: por cada muestra de salida 48 kHz,
  `si = clamp(round(chipLR * 0.5 * 32768))`, `dasp->Run(250)` (250 ciclos =
  12 MHz / 48 kHz, una ejecución por muestra), `dL = (So(0)+So(2))/256`,
  `dR = (So(1)+So(3))/256`, `leftSum += dL*0.3; rightSum += dR*0.3`.
- Topología, ganancias, orden de canales y reloj: **idénticos a MAME**.
- Ruta única: un solo punto de `Run(250)` y de mezcla (machine.cpp:1594);
  la función de la ruta RnG1 (Z80) no toca el DASP.
- `DaspControlWrite/DataWrite/DataRead/StatusRead` replican el protocolo de
  MAME (verificado contra el código fuente; el IRQ gate del bit 0 incluido).

### 3.1. Fix aplicado: escalado de entrada condicional a ST0_SIM

- **Problema**: el mezclador hacía `<<8` incondicional; MAME aplica el factor
  ×256 solo si el propio programa del DSP activa `ST0_SIM` en `st0`.
- **Fix** (`machine/tms57002.h`): `SetSi(ch, sample16)` aplica internamente
  `(st0 & ST0_SIM) ? sample16 << 8 : sample16`, exactamente como el
  `in_scale` de MAME. El mezclador pasa ahora la escala s16.
- **Evidencia de equivalencia**: A/B byte a byte del PCM completo de
  `play_match.mov` (3810 frames) antes/después del fix: **idéntico**
  (`dasp_baseline.pcm` vs `dasp_simfix.pcm`), porque el programa del juego
  mantiene SIM activo (`st0=0x01C6BA` medido en runtime, bit 3 = 1).
  El fix deja el núcleo fiel a MAME si el programa cambiara SIM.

## 4. Evidencias de funcionamiento real del DASP

1. **El 68k de sonido programa el DASP** (traza `CPS2RECOMP_GX4_TRACE`,
   `trace_dasp_proto.log`): secuencia de carga `EC→E8→F8→FC→F0→FC` en
   `pc=0x3490-0x34E2` con escrituras de datos en `pc=0x34A6` (programa y
   coeficientes por el puerto 0x300001), y en runtime conmutación del gate
   `FF/FE` en `pc=0x1B1E/0x1C32`. Coincide con las referencias estáticas
   `MOVE.B #$xx,$500001` (14) y `$300001` (3) en la ROM de sonido
   (505a06+505a07 entrelazada, región ~0x3480-0x3690).
2. **El DSP produce salida real en gameplay** (contador `so≠0` con
   `CPS2RECOMP_AUDIO_TRACE`, `trace_dasp_diag.log`): 0 → 11 794 → 442 949 →
   829 065 → 1 277 493 muestras con señal de 2 400 000 (frames 0..3000):
   más del 50 % de las muestras de la última hora de la prueba llevan señal
   DASP.
3. **Calidad del PCM final** (`dasp_final.pcm`, full_game.mov 3000 frames):
   pico 19661 (61 % FS), **0 muestras en clipping**, **0 clicks aislados**
   (criterio: >2000 con ventana de 8 muestras de silencio a ambos lados);
   el delta máximo consecutivo (11797 @674265) es un transitorio rápido
   legítimo, no una discontinuidad.
4. **No duplicidad**: una sola llamada `Run(250)` por muestra de salida y un
   solo punto de mezcla; `daspRanFor` (ruta antigua por ciclos 68k) queda a 0.

## 5. HIPÓTESIS / PENDIENTE

- HECHO: ruta, ganancias, canales, reloj y protocolo de host conformes a MAME;
  fix SIM aplicado y A/B idéntico; señal DASP real en gameplay; sin clipping
  ni clicks.
- HIPÓTESIS (no bloqueante): la fidelidad fina del contenido DSP (mezcla exacta
  de efectos, niveles relativos con la PCB) requeriría comparar PCM contra
  MAME con la misma secuencia sincronizada; el desfase temporal de POST
  (~9 s) complica el alineado directo. Queda como trabajo opcional.
- PENDIENTE: ninguna acción de código abierta en esta ruta.

## 6. Cambios de código

- `Fuente/machine/tms57002.h`: `SetSi` con escalado condicional a ST0_SIM +
  accesor `St0()` de diagnóstico.
- `Fuente/machine/machine.cpp`: mezclador pasa escala s16 (sin `<<8`);
  getenv residuales de la ruta de audio (`CPS2RECOMP_AUDIO_TRACE`,
  `CPS2RECOMP_AUDIO_DUMP`) movidos a `Gx4HotFlags` (regla: nada de getenv
  fuera de la inicialización); diagnósticos temporales `ATRACE dasp` /
  `ATRACE4`.
- Build: `ninja rungun2.exe` RC 0.
