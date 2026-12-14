# DosAT: MS-DOS para la Game & Watch (retro-go SD)

*[Read in English](README.en.md)*

Un PC con MS-DOS como núcleo externo del firmware **retro-go SD**. Es el
[TinyEMU de Fabrice Bellard](docs/tinyemu-original.md) con la CPU x86 reescrita
en ensamblador para la consola.

- **No hace falta instalar MS-DOS**: el núcleo trae su propio DOS y cada juego
  arranca directamente.
- CPU 386, gráficos CGA, EGA y VGA, sonido AdLib y Sound Blaster, ratón, y
  memoria EMS y XMS.
- Para juegos de PC XT (8088, CGA) está el otro núcleo,
  [DosXT-retro-go-sd](https://github.com/julenvitoria/DosXT-retro-go-sd)
  (`dosxt.bin`). Los dos conviven en la misma tarjeta.

## En la tarjeta SD

```
/cores/dosat.bin           <- el núcleo
/roms/dos/MONKEY.dsk       <- cada juego, como imagen de disco .dsk
/data/dos/dosat/MONKEY.cfg <- su configuración (opcional), con el mismo nombre
```

## Juegos en carpetas: DosAT carpetas (`dosatc.bin`)

Un segundo núcleo que usa el juego tal cual, como una carpeta de archivos, sin
imagen `.dsk`. Sale en retro-go como **DosAT carpetas** y convive con
`dosat.bin` en la misma tarjeta. Jugando va igual de rápido que con `.dsk`.
El nombre es provisional: si todo va bien, este será el núcleo principal.

```
/cores/dosatc.bin      <- el núcleo de carpetas
/cores/dosatc/         <- sus módulos (*.BIN): van siempre con ese dosatc.bin
/roms/dos/MONKEY.dos   <- lo que sale en la lista: ES la configuración del juego
/dos/MONKEY/           <- los archivos del juego: es su disco C:
/data/dos/dosat/       <- lo que escribe el núcleo (no hace falta tocarlo)
```

- **El `.dos` es el `.cfg`**: el mismo texto de la sección
  [Configurar un juego](#configurar-un-juego-cfg), solo que con extensión
  `.dos` y en `/roms/dos/`. El núcleo de carpetas no lee ningún `.cfg` de
  `/data/dos/dosat/` (esos son del núcleo `.dsk`). Un `.dos` vacío es un juego
  sin configuración: botones por defecto y el `AUTOEXEC.BAT` de su carpeta.
- **La carpeta se llama como el `.dos`**: `MONKEY.dos` arranca `/dos/MONKEY/`.
  Si no existe, el núcleo la crea vacía. Dentro, los nombres de archivo han de
  ser de DOS (8.3: `MONKEY.EXE`, `000.LFL`), como en un `.dsk`.
- **Lo que escribe el juego** (sus partidas, su configuración) queda en
  `/dos/MONKEY/`, y se puede copiar al PC o editar.
- **Lo que escribe el núcleo** va a `/data/dos/dosat/`: `MONKEY.ftd`,
  `MONKEY.dosset` (ajustes del menú), y `x86page.swp` y `x86xms.swp`
  (memoria que no cabe en la consola). En `/roms/dos` solo quedan los `.dos`
  y en `/dos` solo las carpetas de los juegos.
- **El mismo juego en `.dsk` y en carpeta** son dos juegos aparte: cada uno con
  su configuración (`/data/dos/dosat/MONKEY.cfg` y `/roms/dos/MONKEY.dos`).
- **Pasar un `.dsk` a carpeta**, en el PC:

  ```
  python3 scripts/dsk2dir.py SD MONKEY.dsk --cfg-dir CARPETA_DE_LOS_CFG
  ```

  Deja `SD/dos/MONKEY/` y `SD/roms/dos/MONKEY.dos` (con `MONKEY.cfg` dentro,
  si está en `CARPETA_DE_LOS_CFG`): se copia `SD` en la raíz de la tarjeta.
  A mano es lo mismo: la carpeta del juego a `/dos/MONKEY/` y su `.cfg`,
  renombrado a `MONKEY.dos`, a `/roms/dos/`.
- **Cargas**: un juego que lee sus archivos y a la vez llena la memoria
  extendida carga algo más lento que desde `.dsk` (Kyrandia: ~39,5 s frente a
  ~37 s).
- Las partidas guardadas de retro-go (PAUSE/SET) no están probadas todavía con
  este núcleo.

## Crear el `.dsk` de un juego

Un `.dsk` es una imagen de disco con los archivos del juego dentro.

**Lo más fácil: [DOS G&W Imager](https://julenvitoria.github.io/dos-gnw-imager/)**, una página web que crea el `.dsk` y
su `.cfg` a partir de la carpeta o el `.zip` del juego. No hay que instalar
nada y los archivos no salen de tu navegador. Descargas un `.zip` que se
descomprime en la raíz de la SD (cada archivo queda en su carpeta), y un
botón aparte baja la última versión de `dosat.bin`, que solo hace falta poner
una vez en `/cores/`.

Desde la línea de comandos, con la carpeta del juego en el PC:

```
python3 scripts/make_dsk.py --src MONKEY --out MONKEY.dsk --autoexec MONKEY
```

`--autoexec` es el programa que arranca el juego. Una imagen de disquete
(`.img`) también vale: basta con cambiarle la extensión a `.dsk`.

Juegos grandes, de CD, de varios disquetes o con instalador:
[**docs/discos.md**](docs/discos.md).

## Configurar un juego (`.cfg`)

> **El `.cfg` que crea DOS G&W Imager es un punto de partida.** Cada juego es
> distinto: pruébalo en la consola y haz tú el ajuste final (sobre todo
> `cycles` y los botones) editando el `.cfg` con cualquier editor de texto.

El `.cfg` es opcional y usa el formato de DOSBox. Un ejemplo completo, con lo
que más se usa:

```ini
; /data/dos/dosat/MONKEY.cfg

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

- Si el juego está en una carpeta del `.dsk`, pon antes `cd \CARPETA` en
  `[autoexec]`. Sin `[autoexec]` se usa el `AUTOEXEC.BAT` del `.dsk`.
- Sin `[gamepad]` quedan los botones por defecto: cruceta = flechas,
  A = Espacio, B = Intro, TIME = Esc.
- Un botón puede mandar hasta 3 teclas a la vez: `a = ctrl+x`.
- **Juegos pesados con DOS/4GW** (Doom, Dark Forces): añade en `[video]`
  `vsync_lock = 2`, que les presta el segundo búfer de pantalla como memoria
  (18 páginas más). En **Doom** pon también `vga_stride = 16384`: sin ella la
  barra de estado sale con rayas o sin fondo al empezar cada nivel.

  ```ini
  [video]
  vga_pages  = 2
  vsync_lock = 2
  vga_stride = 16384    ; solo Doom
  ```
- **Todas las opciones**, perfiles de CPU, sonido y opciones de los propios
  juegos: [**docs/cfg.md**](docs/cfg.md).
- **Nombres de las teclas**, y cómo saber cuáles usa un juego:
  [docs/input/06-gamepad-keys.md](docs/input/06-gamepad-keys.md).

## Controles

| Botón | Qué hace |
|---|---|
| **GAME** | Abre el teclado en pantalla; otra vez, el ratón; otra vez, lo cierra |
| **PAUSE/SET** | Menú de retro-go: velocidad de la CPU, salir… |
| **PAUSE/SET + cruceta** | Volumen (izquierda/derecha) y brillo (arriba/abajo) |

Teclado en pantalla, ratón y cambio de disco:
[docs/controles.md](docs/controles.md).

## Partidas guardadas

Desde el menú de retro-go (**PAUSE/SET**) puedes guardar la partida en
cualquiera de sus huecos y volver a ella cuando quieras. Al lanzar un juego que
tiene partidas guardadas, retro-go te deja elegir entre **Continuar** y empezar
de nuevo.

- **Qué se guarda:** el PC emulado entero: CPU, memoria (también la parte que
  el núcleo tenía en la tarjeta SD), vídeo, sonido y el estado del DOS. Cada
  guardado ocupa algo más de 1 MB; los juegos con DOS/4GW (Doom, Dark Forces)
  bastante más, porque usan mucha memoria extendida.
- **Tarda unos segundos** en guardar y en cargar: todo eso va y viene de la SD.
- **Solo vale con el mismo `dosat.bin` y el mismo `.cfg`.** Si actualizas el
  núcleo o cambias algo que reserva memoria (`vga_pages`, las tarjetas de
  sonido…), los guardados de antes se rechazan: no se carga nada y el juego
  sigue como estaba.
- **El disco del juego no vuelve atrás.** Lo que el juego haya escrito en su
  `.dsk` (sus propias partidas, récords, configuración) se queda como esté.
  Lo más seguro es usar o los guardados de retro-go o las partidas del propio
  juego, no mezclarlos.
- **No funciona con «Cold RAM->NOR»** activado en el menú (viene apagado).

## Más

- [docs/desarrollo.md](docs/desarrollo.md): compilar el núcleo, ramas del
  repositorio y documentación técnica.
- Licencia GPL v2 ([COPYING](COPYING)), la misma que retro-go, para poder usar código de DOSBox. Las partes heredadas del TinyEMU original conservan su licencia MIT ([MIT-LICENSE.txt](MIT-LICENSE.txt)), compatible con la GPL.
