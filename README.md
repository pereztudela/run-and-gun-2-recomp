# Run and Gun 2 Recomp

Recompilación estática (*static recompilation*) del arcade **Run and Gun 2** (Konami, 1996, placa GX505 Type 4) a PC Windows nativo: el programa del juego se traduce a C++ y se ejecuta sobre una recreación propia de la placa, no sobre un emulador.

Versión definitiva (23/12/2026): **16:9 real**, **RIFE (interpolación de fotogramas por GPU/Vulkan)** y **4:3 original intacto**.

**Versión estable:** [v1.0.0](https://github.com/pereztudela/run-and-gun-2-recomp/releases/tag/v1.0.0) · [Todos los releases](https://github.com/pereztudela/run-and-gun-2-recomp/releases)

> **No se incluye la ROM ni ningún dato del juego.** Para jugar necesitas tu propia copia del romset arcade `rungun2` (ver [ROM necesaria](#rom-necesaria)).

## Características

- **16:9 real en partida**, con HUD y marcadores anclados a las esquinas.
- **Pantallas de arte 4:3** (título, menús, REPLAY) centradas en 4:3 con barras negras laterales, sin rayas ni restos en los márgenes.
- **REPLAY** correcto en 16:9: 4:3 centrado, sin cortes ni elementos descolocados.
- **RIFE** aplicado a la partida y no a textos/HUD fijos: la máscara HUD se toma del mismo fotograma base para no mezclar posiciones ni emborronar el marcador.
- **Modo 4:3 original** idéntico al de la versión anterior (se cambia en **Opciones → Gráficos → Forma de imagen**).
- Dos jugadores, DIP de la placa GX4 configurables (sonido estéreo/mono, invertir monitor izquierdo/derecho, una o dos pantallas), volumen, dificultad y tiempos de juego.
- Menú en juego, teclado y mando configurables (los ajustes se guardan en `settings.ini`).

## Contenido del repositorio

| Ruta | Qué es |
| --- | --- |
| `port/`, `machine/`, `video/`, `sound/`, `runtime/`, `recomp-common/`… | Código C++ del port y de la máquina GX505 (base del proyecto [cps2recomp](https://github.com/tmcleroy/cps2recomp), GPL-3.0, adaptada para Run and Gun 2). |
| `fight/`, `model/` | Módulos genéricos heredados de cps2recomp que el port sigue compilando y enlazando (`port/main.cpp` y `port/netplay.cpp` llaman a sus funciones). Run and Gun 2 no usa los modos de lucha ni el visor de modelo, pero quitarlos exige refactorizar el motor; no contienen datos del juego. |
| `tools/` | Herramientas en Python para traducir el programa 68000/Z80 del juego (`recomp.py`, `recompz80.py`, …). |
| `games/rungun2/game.cfg` | Descripción del romset `rungun2`: ficheros, CRC, DIP, relojes y opciones. |
| `deps/ncnn/` | ncnn precompilado con Vulkan (necesario para compilar la variante con RIFE sin descargar nada). |
| `models/rife-v4.6/` | Modelo RIFE v4.6 (`flownet.bin` / `flownet.param`) que usa el juego al ejecutarse. |
| `config/settings.ini` | Configuración de referencia: 16:9, RIFE, presentación y mandos/teclas por defecto. |
| `assets/RnG2.ico` | Icono del ejecutable. |
| `compilar.sh` | Compilación de la variante con RIFE (MSYS2 UCRT64). |
| `docs/proyecto/` | Informes técnicos finales en español: anclajes 16:9, PSAC, controles, audio DASP, rendimiento y sprite 40A0. |
| `docs/UPSTREAM_CPS2RECOMP_README.md` | README original de cps2recomp (créditos y licencia). |

## ROM necesaria

El juego **no incluye la ROM**. Necesitas tu propia copia del romset de MAME **`rungun2`** (Run and Gun 2, ver UAA). Son estos 24 ficheros (CRC-32 entre paréntesis; `505a22.9r` y `505a23.7r` se usan a la vez como gráficos y como samples):

| Fichero | Tamaño (bytes) | CRC-32 |
| --- | ---: | --- |
| `300a01.34k` | 131072 | `D5FA95F5` |
| `505uaa03.27b` | 524288 | `AD7F9DED` |
| `505uaa02.31b` | 524288 | `CFCA23F7` |
| `505a05.29r` | 1048576 | `5DA5D695` |
| `505a04.31r` | 1048576 | `11A73F01` |
| `505a08.25m` | 2097152 | `442ED3EC` |
| `505a09.25r` | 2097152 | `3E1D5A15` |
| `505a10.23m` | 2097152 | `FC315EE0` |
| `505a11.23r` | 2097152 | `75C13DF0` |
| `505a12.21m` | 2097152 | `421D5034` |
| `505a13.21r` | 2097152 | `E60C5191` |
| `505a14.14m` | 2097152 | `356A75B0` |
| `505a15.18r` | 2097152 | `D9AB1E6C` |
| `505a16.16m` | 2097152 | `CA9C2193` |
| `505a17.16r` | 2097152 | `8176F2F5` |
| `505a18.18m` | 2097152 | `C12BACFE` |
| `505a19.14r` | 2097152 | `FFDE4F17` |
| `505a20.11m` | 1048576 | `A6A300FB` |
| `505a21.11r` | 1048576 | `03FDA175` |
| `505a22.9r` | 2097152 | `C2B67A9D` |
| `505a23.7r` | 2097152 | `67F03445` |
| `505a24.22h` | 2097152 | `70E906DA` |
| `505a06.9m` | 131072 | `920013F1` |
| `505a07.7m` | 131072 | `5641C603` |

**Dónde va:** descomprime el romset en una carpeta `rom/rungun2/` **junto al ejecutable** (`rungun2.exe`). El juego comprueba nombre y CRC de cada fichero y avisa si falta alguno o no coincide. También puedes dejarla en otro sitio y arrancar con `rungun2.exe --rom "D:\ruta\a\rungun2"`.

Así debe quedar la carpeta de juego una vez compilado:

```text
Run and Gun 2 Recomp/
├── rungun2.exe                (build/rungun2.exe)
├── SDL3.dll y DLLs de MinGW   (si compilas sin enlazado estático)
├── settings.ini               (copia de config/settings.ini; opcional, se crea solo)
├── models/rife-v4.6/          (flownet.bin, flownet.param)
└── rom/rungun2/               (tus 24 ficheros de la tabla)
```

Doble clic en `rungun2.exe` para jugar. **Esc** abre el menú; en **Opciones → Gráficos** están la forma de imagen (16:9 / 4:3), RIFE y la frecuencia de presentación.

### Controles por defecto (config/settings.ini)

| | Moneda | Start | Mover | Botón 1 | Botón 2 | Botón 3 |
| --- | --- | --- | --- | --- | --- | --- |
| Jugador 1 | `5` | `1` | Flechas | `Ctrl izq.` | `Alt izq.` | `Espacio` |
| Jugador 2 | `6` | `2` | `R` `F` `D` `G` | `A` | `S` | `Q` |

Se pueden cambiar en el menú de opciones (y con mando).

## Compilar desde el código fuente

Probado en Windows con **MSYS2 UCRT64** (gcc, CMake, Ninja, SDL3, zlib, Vulkan). En una consola MSYS2 UCRT64:

```bash
pacman -S --needed make \
  mingw-w64-ucrt-x86_64-gcc mingw-w64-ucrt-x86_64-cmake mingw-w64-ucrt-x86_64-ninja \
  mingw-w64-ucrt-x86_64-sdl3 mingw-w64-ucrt-x86_64-zlib \
  mingw-w64-ucrt-x86_64-python mingw-w64-ucrt-x86_64-vulkan-loader
```

1. **Genera el código traducido del juego** con tu propia ROM (indica una ruta **sin espacios**):

   ```bash
   make GAME=rungun2 ROM=/c/ruta/a/tu/rom/rungun2 NO_APP=1 -j$(nproc)
   ```

   La primera pasada construye el intérprete y extrae el programa del juego a `work/rungun2/`; la segunda traduce y compila el juego (`build/rungun2/rungun2.exe`). Si el proceso se cortara, vuelve a lanzar el mismo comando.

2. **Compila la variante con RIFE (GPU/Vulkan):**

   ```bash
   ./compilar.sh
   ```

   Resultado: `build/rungun2.exe` (enlaza el ncnn incluido en `deps/ncnn` y usa `assets/RnG2.ico`).

3. Copia `build/rungun2.exe` a tu carpeta de juego, junto con `models/rife-v4.6/` (incluido en el repo), las DLLs de SDL3/MinGW si tu compilación las necesita y `rom/rungun2/`. Para empezar con la configuración de referencia (16:9 + RIFE), copia `config/settings.ini` como `settings.ini` junto al ejecutable.

> La carpeta `work/` y `build/` se generan al compilar y están ignoradas por Git. La ROM nunca se copia dentro del repositorio.

## Créditos y licencia

- Proyecto derivado de **[CPS-2 Recomp](https://github.com/tmcleroy/cps2recomp)** de Tommy McLeroy, licencia **GPL-3.0-only**. Ver [`LICENSE`](LICENSE), [`THIRD_PARTY_NOTICES.md`](THIRD_PARTY_NOTICES.md) y [`docs/UPSTREAM_CPS2RECOMP_README.md`](docs/UPSTREAM_CPS2RECOMP_README.md).
- RIFE v4.6 y el modelo `rife-v4.6`: [nihui/rife-ncnn-vulkan](https://github.com/nihui/rife-ncnn-vulkan) (MIT). ncnn: BSD-3-Clause. Shaders de interpolación: nihui (MIT).
- **Este repositorio no contiene ROMs, claves ni datos del juego.** No está afiliado a Konami; *Run and Gun* es marca de sus titulares y aquí solo se usa para identificar el juego con el que trabaja el port.

## English summary

Native static recompilation of Konami's arcade **Run and Gun 2** (GX505 Type 4, 1996) for Windows PC, based on [cps2recomp](https://github.com/tmcleroy/cps2recomp) (GPL-3.0). Final build with real 16:9 widescreen, anchored HUD, GPU RIFE frame interpolation (ncnn/Vulkan) and untouched original 4:3 mode. **No ROMs or game data are included**: you must supply your own `rungun2` MAME ROM set (files and CRC-32 listed above) in `rom/rungun2/` next to the executable. Build with MSYS2 UCRT64: `make GAME=rungun2 ROM=/path/to/rom/rungun2 NO_APP=1` followed by `./compilar.sh`.
