# Mapa de anclajes 16:9 — Run and Gun 2 Recomp

- **Fecha:** 2026-12-22
- **Alcance:** fase de análisis visual 16:9. No se modifica código, no se compila y no se implementa el modo 16:9.
- **Base de trabajo:** `Documentacion\HANDOFF_16_9.md` y `Documentacion\salidas\INVENTARIO_16_9.md` de Flint; dumps `gx4_chipram_dump_*.bin`; renderizadores `gx4_layers.py`, `gx4_layers_wide.py`, `psac_384.py`, `psac_wide.py`; capturas MAME 0.279 existentes.
- **Herramienta de verificación de vídeo/hardware:** MAME 0.279 (`Temp\vibe\mame279\mame.exe`, versión 0.279). XML en `Temp\169_analisis\mame_rungun2.xml`.
- **Resultados visuales:** `Documentacion\PREVISUALIZACIONES_16_9.md` e imágenes en `Temp\169_analisis\previews_512\`.

---

## 1. Conclusiones verificadas y correcciones al inventario

1. **La resolución nativa de vídeo es 384×224, no 288×224.** El XML de MAME 0.279 para `rungun2` declara `screen2` de tipo `raster`, `width="384" height="224"`, refresh 59.185606 Hz, pixclock 62060606. El objetivo 512×224 con PAR 7:9 equivale a 16:9 (512×7/9 / 224 = 1.777…). El enunciado de la tarea menciona “imagen original de 288×224”; ese valor no coincide con el driver MAME 0.279 ni con los dumps/renderizadores del proyecto (todos trabajan en 384×224). Se mantiene el análisis sobre 384×224 → 512×224 (+64 px por lado). **Si el 288×224 corresponde a otro modo interno, este análisis debe repetirse con ese base; está documentado como pendiente de confirmación.**

2. **El HUD no está en sprites.** Los elementos de HUD, marcadores, textos y paneles se localizan en las capas de tiles K056832: `C` (barra superior), `D` (barra inferior) y `A` (INSERT COIN / indicador). El inventario de Flint anotaba “sprites HUD/UI”; ese anotado es incorrecto. Los sprites (K055673) son los jugadores/bola del juego, no el HUD. El PSAC (K053936) es el fondo/cancha. Esta corrección cambia el criterio de anclaje: el HUD se recoloca como capas de tiles, no como sprites.

3. **El PSAC se extiende coherentemente a 512.** Para cada escena con PSAC, `psac_wide.py` produce un 512×224 y el centro 384 de esa imagen es idéntico al PSAC 384 (`diff = 0` en demo 2100, team 3100, match 3400 y FBI 4400). Los márgenes izquierdo/derecho de 64 px contienen contenido (12.971–14.328 píxeles de ink según escena). El título 1864 tiene PSAC en cero (ctrl 0), por lo que su fondo son las capas A/B a pantalla completa.

4. **Las capas K056832 no traen contenido en los márgenes de 64 px.** Los renderizadores `wide_A/B/C/D` muestran ink solo en el centro 384 (márgenes 0). Por tanto, un motor 16:9 real debe extender/escalar los tilemaps K056832 (páginas o duplicado de bordes) para cubrir los nuevos 64 px; el PSAC ya cubre los márgenes. Las previsualizaciones de capas+PSAC usan el PSAC ampliado y las capas ampliadas; los paneles HUD se recolocan aparte.

5. **La comparación de PSAC de Flint mezclaba modos.** Esta fase rehace la comprobación en modo simple/same-frame: para cada escena, el centro 384 del PSAC ampliado se compara con el PSAC 384 del mismo dump y mismo modo. No se usa la comparación mixta anterior. El resultado es identidad (`diff = 0`) en las cuatro escenas con PSAC.

6. **Las capturas de proyecto y los dumps no están state-aligned para el HUD.** Las capturas 384 (match 3400, team 3100, demo 2100, title 1864) no coinciden en la posición exacta del HUD con las capas de los dumps (por ejemplo, el panel derecho de la captura de match aparece desplazado respecto al bbox de la capa C del dump 3400). Por eso las previsualizaciones con sprites se guardan como referencia no validada (`Temp\169_analisis\referencia_no_validada\`) y no se usan para justificar el mapa de anclajes. La propuesta validada es la composición de capas+PSAC de los dumps.

---

## 2. Método

- Se renderizaron las capas A–D a 384×224 (`gx4_layers.py`) y a 512×224 (`gx4_layers_wide.py`), y el PSAC a 384 y 512 (`psac_384.py`, `psac_wide.py`).
- Se midieron bboxes de capas y componentes conexos (no negro) para identificar paneles, textos y grupos HUD.
- Se definieron grupos HUD por esquina: `C_left`, `C_right`, `D_left`, `D_right` y `A` (INSERT COIN). El grupo incluye el panel y su texto; el texto central de D y el panel central de B **no** se mueven.
- Para las previsualizaciones de capas+PSAC: se compone PSAC 512 + capas 512; en cada capa se limpia la zona antigua del grupo (bbox 384 + 64 en X) y se pega el grupo recortado de la capa 384 en su nueva posición. Así se elimina el HUD antiguo y se coloca el nuevo en el extremo, sin duplicar.
- Las previsualizaciones “full” con sprites usan capturas 384 y márgenes espejados; se marcan como referencia no validada por la desalineación de estado descrita arriba.

---

## 3. Mapa de anclajes por escena

Notas de coordenadas: bbox inclusiva `(x0,y0,x1,y1)` en píxeles de 384×224 o 512×224. “Centrado” significa que se conserva el centro de la escena (el desplazamiento base es +64 en X para pasar de 384 a 512). “Borde” significa anclaje al extremo izquierdo (x=0) o derecho (x=511). “Pantalla completa” significa que la capa/elemento ya cubre todo el ancho y no se desplaza.

### 3.1 Attract/demo — dump 2100 (`Temp\vibe\bg19\ours2100\gx4_chipram_dump_2100.bin`)

| Elemento | Capa / procedencia | Actual 384 | Propuesto 512 | Criterio | Tipo |
|---|---|---|---|---|---|
| Fondo/cancha | PSAC2 (K053936) | pantalla 384×224 | 512×224 ampliado | Extender con scroll; centro 384 idéntico | Fondo |
| Texto central pequeño (marca/score) | Capa B | 122,96 → 255,112 | 186,96 → 319,112 | Mantener centrado (+64), no es panel de borde | Centrado |
| Barra superior: panel izq. | Capa C | 7,0 → 83,34 | 0,0 → 76,34 | Anclar a borde izquierdo; el texto interno viaja con el panel | Borde izq. |
| Barra superior: panel der. | Capa C | 298,0 → 374,34 | 435,0 → 511,34 | Anclar a borde derecho; texto interno viaja con el panel | Borde der. |
| Hueco central de C (background) | Capa C / PSAC | 84,0 → 297,35 | 148,0 → 361,35 | No es elemento; se cubre con fondo extendido | Fondo |
| Barra inferior: panel izq. + texto | Capa D | 15,168 → 64,216 | 0,168 → 49,216 | Anclar a borde izquierdo | Borde izq. |
| Barra inferior: panel der. + texto | Capa D | 311,184 → 368,216 | 454,184 → 511,216 | Anclar a borde derecho | Borde der. |
| Texto central de D (SHOT/OPPONENT/equipos) | Capa D | 72,199 → 295,215 | 136,199 → 359,215 | Mantener centrado; no se toca | Centrado |
| INSERT COIN (parpadeo) | Capa A | 283,216 → 368,224 | 426,216 → 511,224 | Anclar a borde derecho | Borde der. |

### 3.2 Selección de equipo — dump 3100 (`Temp\vibe\bugs_20261220\team_logo\dumps\gx4_chipram_dump_3100.bin`)

| Elemento | Capa / procedencia | Actual 384 | Propuesto 512 | Criterio | Tipo |
|---|---|---|---|---|---|
| Fondo/cancha | PSAC2 | pantalla 384×224 | 512×224 ampliado | Extender con scroll; centro 384 idéntico | Fondo |
| Logo/scoreboard central (248×73) | Capa B | 68,64 → 316,137 | 132,64 → 380,137 | Mantener centrado; es gráfico escena, no HUD de borde | Centrado |
| Barra superior: panel izq. | Capa C | 7,0 → 83,34 | 0,0 → 76,34 | Anclar borde izquierdo | Borde izq. |
| Barra superior: panel der. | Capa C | 298,0 → 374,34 | 435,0 → 511,34 | Anclar borde derecho | Borde der. |
| Hueco central de C | Capa C / PSAC | 84,0 → 297,35 | 148,0 → 361,35 | Fondo extendido | Fondo |
| Barra inferior: panel izq. + texto | Capa D | 15,168 → 64,212 | 0,168 → 49,212 | Anclar borde izquierdo | Borde izq. |
| Barra inferior: panel der. + texto | Capa D | 311,184 → 368,212 | 454,184 → 511,212 | Anclar borde derecho | Borde der. |
| Texto central de D | Capa D | 72,199 → 295,215 | 136,199 → 359,215 | Mantener centrado | Centrado |
| INSERT COIN | — | ausente | ausente | No hay elemento A en este frame | — |

### 3.3 Partido — dump 3400 (`Temp\vibe\full_game\gx4_chipram_dump_3400.bin`)

| Elemento | Capa / procedencia | Actual 384 | Propuesto 512 | Criterio | Tipo |
|---|---|---|---|---|---|
| Fondo/cancha | PSAC2 | pantalla 384×224 | 512×224 ampliado | Extender con scroll; centro 384 idéntico | Fondo |
| Scoreboard central (248×73) | Capa B | 68,64 → 316,137 | 132,64 → 380,137 | Mantener centrado | Centrado |
| Barra superior: panel izq. | Capa C | 7,0 → 83,34 | 0,0 → 76,34 | Anclar borde izquierdo | Borde izq. |
| Barra superior: panel der. | Capa C | 298,0 → 374,34 | 435,0 → 511,34 | Anclar borde derecho | Borde der. |
| Hueco central de C | Capa C / PSAC | 84,0 → 297,35 | 148,0 → 361,35 | Fondo extendido | Fondo |
| Barra inferior: panel izq. + texto | Capa D | 15,168 → 64,216 | 0,168 → 49,216 | Anclar borde izquierdo | Borde izq. |
| Barra inferior: panel der. + texto | Capa D | 311,184 → 368,216 | 454,184 → 511,216 | Anclar borde derecho | Borde der. |
| Texto central de D | Capa D | 72,199 → 295,215 | 136,199 → 359,215 | Mantener centrado | Centrado |
| INSERT COIN (parpadeo) | Capa A | 283,216 → 368,224 | 426,216 → 511,224 | Anclar borde derecho | Borde der. |

### 3.4 Título — dump 1864 (`Temp\vibe\title_dumps\gx4_chipram_dump_1864.bin`)

| Elemento | Capa / procedencia | Actual 384 | Propuesto 512 | Criterio | Tipo |
|---|---|---|---|---|---|
| Fondo/logo título | Capas A+B a pantalla completa | A 0,0 → 383,223; B 0,0 → 383,223 | A/B 512 ampliado | Mantener pantalla completa; extender tilemaps; no desplazar | Pantalla completa |
| PSAC | — | cero (ctrl 0) | cero | No hay PSAC; el fondo es A/B | — |
| HUD / marcadores / paneles | — | ausentes | ausentes | El título no usa C/D/A HUD | — |

### 3.5 FBI / INSERT COIN — dump 4400 (`Temp\vibe\checks_20261221\fbi_dump4400\gx4_chipram_dump_4400.bin`)

| Elemento | Capa / procedencia | Actual 384 | Propuesto 512 | Criterio | Tipo |
|---|---|---|---|---|---|
| Fondo/cancha | PSAC2 | pantalla 384×224 | 512×224 ampliado | Extender con scroll; centro 384 idéntico | Fondo |
| Grafo full-screen | Capa B | 0,0 → 383,223 | 0,0 → 511,223 | Mantener pantalla completa | Pantalla completa |
| INSERT COIN (parpadeo) | Capa A | 243,216 → 327,223 | 426,216 → 511,223 | Anclar borde derecho; el A antiguo queda cubierto por B full-screen | Borde der. |
| HUD C/D | — | ausentes | ausentes | FBI no usa barras C/D | — |

---

## 4. Reglas globales de recolocación

- **No hay desplazamiento uniforme.** Solo se mueven los cinco grupos de borde: `C_left`, `C_right`, `D_left`, `D_right` y `A`. El panel/scoreboard central de B y el texto central de D permanecen en el eje central (+64). Las capas full-screen (B en FBI/título, PSAC) no se desplazan.
- **Anclaje de borde:** los paneles de C/D y el INSERT COIN se pegan en x=0 o x=511 conservando su arte y su altura; el texto interno viaja con el panel. El antiguo grupo se limpia de la capa ampliada para no dejar duplicado.
- **Centrado:** B central y texto central de D se conservan en la posición +64; no se ajustan a los bordes.
- **Fondo:** el PSAC se extiende con scroll y su centro 384 es idéntico. Las capas K056832 necesitan extensión de páginas/bordes por parte del motor; las previsualizaciones usan las capas ampliadas y el PSAC para los márgenes.
- **Sprites:** los sprites de jugadores/bola no se recolocan como HUD. En una composición 16:9 real deben desplazarse +64 con la vista centrada (o seguir el cámara). Las previsualizaciones validadas de esta fase son de capas+PSAC y no incluyen sprites; ver limitaciones.

---

## 5. Comprobación de PSAC en modo simple (same-frame / same-mode)

| Escena | Modo PSAC | Centro 384 del PSAC 512 vs PSAC 384 | Ink margen izq./der. 64 px | Resultado |
|---|---|---|---|---|
| demo 2100 | line_mode True | diff 0 | 13.723 / 13.358 | Coherente |
| team 3100 | line_mode True | diff 0 | 14.328 / 14.328 | Coherente |
| match 3400 | line_mode True | diff 0 | 13.441 / 13.711 | Coherente |
| FBI 4400 | line_mode True | diff 0 | 12.971 / 13.024 | Coherente |
| title 1864 | PSAC cero | — | 0 / 0 | Fondo A/B, no PSAC |

La comparación es entre el PSAC ampliado y el PSAC 384 del **mismo dump/mismo frame**, no entre modos distintos. El título no tiene PSAC; su fondo es A/B full-screen.

---

## 6. Validación de las previsualizaciones de capas+PSAC

Medida: `layers vs noshift` (con grupos vs sin grupos) en las bboxes antiguas/nuevas; central 512 en `x=150..350, y=40..160`; arte de grupo completo vs previzualización full.

| Escena | Central diff | Grupo | Old removed | New added |
|---|---|---|---|---|
| demo 2100 | 0 | C_left / C_right / D_left / D_right / A | 1721 / 1738 / 1623 / 1399 / 449 | 1815 / 1793 / 1622 / 1389 / 449 |
| team 3100 | 0 | C_left / C_right / D_left / D_right | 1744 / 1715 / 1751 / 1364 | 1837 / 1767 / 1751 / 1364 |
| match 3400 | 0 | C_left / C_right / D_left / D_right / A | 1738 / 1714 / 1611 / 1404 / 449 | 1836 / 1758 / 1611 / 1401 / 449 |
| title 1864 | 0 | — | — | — |
| FBI 4400 | 0 | A | 0 (A antiguo cubierto por B full-screen) | 441 |

- El diff central es 0 en todas las escenas: el contenido central (B, texto central de D, fondo) se conserva.
- Los grupos antiguos se eliminan y los nuevos se añaden; el arte de grupo coincide entre la previzualización de capas y la referencia full (`diff 0` en el arte).
- FBI: el A antiguo está cubierto por la capa B full-screen; no se observa duplicado visible. El A nuevo aparece en el borde derecho.
- Dimensiones: todas las previsualizaciones de capas+PSAC son 512×224.

---

## 7. Información faltante / hipótesis / pruebas necesarias

1. **Base 288×224 vs 384×224.** MAME 0.279 y los dumps/renderizadores usan 384×224. Si el 288×224 es un modo interno real, el desplazamiento sería +112 px por lado (512−288)/2 y todo el mapa debe repetirse. **Prueba necesaria:** confirmar con el usuario/engenheiro del modo objetivo o con un captur MAME 0.279 del modo 288×224; el XML actual no lo muestra.
2. **Sprites en las previsualizaciones.** El renderizador full offline (`gx4_full.py`) produce una overlay de sprite que cubre la pantalla completa y no coincide con las capturas; además las capturas no están state-aligned con los dumps para el HUD. **Prueba necesaria:** corregir/verificar el renderizador de sprites y alinear estado por registros (no por número de frame); entonces generar previsualizaciones 512 con sprites sobre la capas+PSAC validadas.
3. **Texto exacto.** El mapa usa bboxes/componentes de capas y etiquetas conocidas del informe PSAC (`SCORE`, `SHOT`, `OPPONENT`, `PHOENIX`, `ORLANDO`, `INSERT COIN`). No hay OCR verificado de cada carácter. **Prueba necesaria:** OCR sobre las capturas 384 o un dump de capa de textos si se necesita posiciones por cadena.
4. **FBI sin captura full.** El frame 4400 tiene `disp=0F` (capas, sprites off), por lo que la previsión FBI de capas+PSAC es completa para ese frame. Si se necesita FBI con sprites, hay que capturar ese estado.
5. **Título.** El dump 1864 tiene `disp=03` (capas A/B, sprites off) y PSAC cero. La previsión de título es de capas A/B. Si el título final incluye sprites en otro frame, hay que capturarlo.
6. **PAR/aspecto.** 512×224 es 16:7 en píxeles; con PAR 7:9 equivale a 16:9. Confirmar que el destino usa ese PAR; si el destino espera 512×288 u otra relación, repetir el cálculo.

---

## 8. Siguiente tarea recomendada

1. Confirmar la base de resolución (384×224 vs 288×224) y el PAR de destino.
2. Corregir/verificar el renderizador de sprites y alinear estado por registros para producir previsualizaciones 512 completas con sprites.
3. Con autorización, implementar en el render/video: extensión horizontal de las capas K056832 a 512 (páginas/bordes) y tabla de anclajes para los cinco grupos (`C_left`, `C_right`, `D_left`, `D_right`, `A`), dejando B central y texto central de D en +64; PSAC ya extiende.
4. Añadir pruebas automáticas: centro 384 del PSAC 512 = PSAC 384, diff central 0, old/new group counts, ausencia de duplicado HUD, y comparación same-mode de PSAC.