# DosAT: MS-DOS para la Game & Watch (retro-go SD)

*[Read in English](README.md)*

Un PC con MS-DOS como núcleo externo del firmware **retro-go SD**. Nació
de la [adaptación de TinyEMU de slash-proc](https://github.com/slash-proc/tinyemu),
obra de Doug Danat, que reescribió en ensamblador para esta consola la CPU x86
del [TinyEMU de Fabrice Bellard](docs/tinyemu-original.md).

- **No hace falta instalar MS-DOS**: el núcleo trae su propio DOS y cada juego
  arranca directamente.
- CPU 386, gráficos CGA, EGA y VGA, sonido AdLib y Sound Blaster, ratón, y
  memoria EMS y XMS.
- Para juegos de PC XT (8088, CGA) está el otro núcleo,
  [DosXT-retro-go-sd](https://github.com/julenvitoria/DosXT-retro-go-sd)
  (`dosxt.bin`). Los dos conviven en la misma tarjeta.

**Contenido:** [En la tarjeta SD](#en-la-tarjeta-sd) ·
[Configurar un juego](#configurar-un-juego-cfg) ·
[Si un juego no arranca](#si-un-juego-no-arranca) · [Controles](#controles) ·
[Partidas guardadas](#partidas-guardadas) · [Guías](#guías) ·
[Qué falta](#qué-falta) · [Créditos](#créditos) · [Licencia](#licencia)

## En la tarjeta SD

Descarga `dosat-sd.zip` de la
[última versión](https://github.com/julenvitoria/DosAT-retro-go-sd/releases/latest)
y copia lo que trae dentro a la tarjeta. No incluye ningún juego: usa los tuyos.

Cada juego es una carpeta con sus archivos, tal cual, sin imagen de disco.

```
/cores/dosat.bin       <- el núcleo
/cores/dosat/          <- sus módulos (*.BIN): van siempre con ese dosat.bin
/roms/dos/MONKEY.dos   <- lo que sale en la lista: ES la configuración del juego
/dos/MONKEY/           <- los archivos del juego: es su disco C:
/data/dos/dosat/       <- lo que escribe el núcleo (no hace falta tocarlo)
```

- **Poner un juego**: copia su carpeta a `/dos/MONKEY/` y crea
  `/roms/dos/MONKEY.dos`. Los dos nombres han de coincidir: el del `.dos` es
  el que sale en la lista y el de la carpeta que el juego ve como `C:`.
- **O que lo prepare Game Prep**: [esta página](https://julenvitoria.github.io/game-prep-retro-go-sd/)
  convierte los archivos de un juego en su carpeta y su `.dos`, listos para
  copiar a la tarjeta.
- **Cada juego solo ve su carpeta**: no puede tocar la de otro juego ni el
  resto de la tarjeta.
- **El `.dos` es el `.cfg`**: el texto de
  [Configurar un juego](#configurar-un-juego-cfg), con extensión `.dos`. Un
  `.dos` vacío también vale: botones por defecto y el `AUTOEXEC.BAT` de la
  carpeta. Si `/dos/MONKEY/` no existe, el núcleo la crea vacía.
- **Nombres de DOS**: dentro de la carpeta, los archivos han de tener nombres
  8.3 (`MONKEY.EXE`, `000.LFL`), como en un PC de la época.
- **Lo que escribe el juego** (sus partidas, su configuración) queda en
  `/dos/MONKEY/`, y se puede copiar al PC o editar.
- **Lo que escribe el núcleo** va a `/data/dos/dosat/`: `MONKEY.ftd`,
  `MONKEY.dosset` (ajustes del menú), y `x86page.swp` y `x86xms.swp`
  (memoria que no cabe en la consola).

Cómo preparar un juego paso a paso, y los grandes, de CD, de varios disquetes
o con instalador: [**docs/discos.md**](docs/discos.md).

## Configurar un juego (`.cfg`)

> **Un `.cfg` de otro sitio (Game Prep, otro jugador) es un punto de
> partida.** Cada juego es distinto: pruébalo en la consola y haz tú el ajuste
> final (sobre todo `cycles` y los botones) editando el `.dos` con cualquier
> editor de texto.

El `.cfg` es opcional y usa el formato de DOSBox. Un ejemplo completo, con lo
que más se usa:

```ini
; /roms/dos/MONKEY.dos

[cpu]
cycles = max          ; velocidad: max, o 330 (PC XT) … 4500 (386DX a 25 MHz)

[dos]
xms = true            ; memoria extendida, para juegos que la piden
ems = false           ; memoria expandida

[autoexec]
monkey a              ; el programa, con sus opciones (a = música AdLib)

[gamepad]
mouse  = on           ; la cruceta mueve el puntero del ratón
b      = click        ; B: botón izquierdo del ratón
a      = click2       ; A: botón derecho
start  = enter        ; START: tecla Intro
select = esc          ; SELECT: tecla Esc
time   = f5           ; TIME: F5 (en Monkey Island, guardar partida)
```

- Si el juego está en una subcarpeta, pon antes `cd \CARPETA` en
  `[autoexec]`. Sin `[autoexec]` se usa el `AUTOEXEC.BAT` de la carpeta del
  juego.
- Sin `[gamepad]` quedan los botones por defecto: cruceta = flechas,
  A = Espacio, B = Intro, TIME = Esc.
- Un botón puede mandar hasta 3 teclas a la vez: `a = ctrl+x`.
- **Los juegos pesados con DOS/4GW** (Doom, Doom II, Heretic, Hexen, Dark
  Forces) necesitan unas líneas más: [listas para copiar](docs/cfg.md#juegos-pesados-listos-para-copiar).
- **Todas las opciones**, perfiles de CPU, sonido y opciones de los propios
  juegos: [**docs/cfg.md**](docs/cfg.md).
- **Nombres de las teclas**, y cómo saber cuáles usa un juego:
  [docs/input/06-gamepad-keys.md](docs/input/06-gamepad-keys.md).

## Si un juego no arranca

- **Se para y la pantalla dice qué le falta**: algunos juegos posteriores
  necesitan algo que el núcleo aún no tiene: vídeo SVGA (VESA), VCPI o la
  paginación del 386. Si un juego se para poco después de pedirlo, la pantalla
  dice cuál. Eso no se arregla con ningún ajuste.
- **Dice FALTAN ARCHIVOS DE JUEGO y vuelve a la lista**: no está el programa
  que se nombra debajo. Copia los archivos del juego a `/dos/NOMBRE`, con el
  mismo nombre que su `.dos`, y repasa la última línea de `[autoexec]`.
- **Arranca y vuelve a empezar solo tras un aviso**: resulta que el juego
  necesita toda la memoria de vídeo. El núcleo lo recuerda y lo arranca de
  nuevo con ella; no hay que hacer nada.
- **Cualquier otra cosa** (pantalla negra, velocidad rara, sin sonido): prueba
  con otro `cycles`, y con `xms` o `ems`, y mira el programa de configuración
  del propio juego. Todas las opciones están en [docs/cfg.md](docs/cfg.md).

## Controles

| Botón | Qué hace |
|---|---|
| **GAME** | Abre el teclado en pantalla; otra vez, el ratón; otra vez, lo cierra |
| **PAUSE/SET** | Menú de retro-go: velocidad de la CPU, salir… |
| **PAUSE/SET + cruceta** | Volumen (izquierda/derecha) y brillo (arriba/abajo) |

Teclado en pantalla, ratón y cambio de disco:
[docs/controles.md](docs/controles.md).

## Partidas guardadas

Con **PAUSE/SET** se abre el menú de retro-go, desde donde se guarda el PC
entero en un hueco y se vuelve a cargar. Dos cosas a saber:

- **Un guardado solo vale con el mismo `dosat.bin` y el mismo `.dos`.** Al
  actualizar el núcleo, los anteriores se rechazan, sin estropearse.
- **Las partidas del propio juego valen siempre**: son archivos de su carpeta.

Qué se guarda, cuánto tarda y qué conviene evitar:
[docs/guardados.md](docs/guardados.md).

## Guías

| Página | Qué trae |
|---|---|
| [Preparar los juegos](docs/discos.md) | Paso a paso; los grandes, de CD, de varios disquetes, con instalador |
| [Todas las opciones](docs/cfg.md) | Todas las claves del `.dos`, velocidades, sonido, memoria |
| [Controles](docs/controles.md) | Botones, teclado en pantalla, ratón, cambio de disco |
| [Nombres de las teclas](docs/input/06-gamepad-keys.md) | Qué poner en `[gamepad]` y cómo saber las teclas de un juego |
| [Partidas guardadas](docs/guardados.md) | Qué se guarda, cuánto tarda, qué conviene evitar |
| [Desarrollo](docs/desarrollo.md) | Compilar el núcleo, las ramas, la documentación técnica |

## Qué falta

- Vídeo SVGA (VESA), VCPI y la paginación del 386: los juegos que los necesitan
  no funcionan.
- Los juegos más grandes van más lentos que en un PC: Hexen da de 3 a 4
  imágenes y media por segundo.
- Solo se ha probado una parte de los juegos de la época.

## Créditos

- **[slash-proc/tinyemu](https://github.com/slash-proc/tinyemu), de Doug Danat**:
  DosAT nació de esta adaptación de TinyEMU a la Game & Watch y la continúa desde
  el 14 de octubre de 2026. La CPU en ensamblador, el DOS, la paginación de la
  memoria, el vídeo y el sonido empezaron allí, y buena parte de ese código sigue
  en el núcleo. Sus commits están en el historial de este repositorio.
- [gwemu](https://github.com/slash-proc/gwemu), también de slash-proc: el
  emulador de la consola con el que se prueba DosAT.
- [TinyEMU de Fabrice Bellard](docs/tinyemu-original.md), del que parte esa
  adaptación.

El sonido
AdLib es emu8950, de Mitsutaka Okazaki, y las tarjetas se leen con FatFs, de
ChaN. [DOSBox-X](https://dosbox-x.com) es la referencia con la que se comparan
sus respuestas.

## Licencia

GPL v2 ([COPYING](COPYING)), la misma que retro-go, para poder usar código de
DOSBox. Las partes heredadas de TinyEMU y de la adaptación de slash-proc conservan su
licencia MIT
([MIT-LICENSE.txt](MIT-LICENSE.txt)), compatible con la GPL.
