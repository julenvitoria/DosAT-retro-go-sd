# El `.cfg` de cada juego

*[Read in English](cfg.en.md)*

*Todo lo que se puede poner en el `.cfg` de un juego para el núcleo TinyEMU
(`dosat.bin`). Vuelve al [README](../README.es.md).*

## Dónde va

El `.cfg` **es el `.dos`** del juego: `/roms/dos/MONKEY.dos`, el archivo que
sale en la lista de retro-go y que arranca la carpeta `/dos/MONKEY/` (ver
[discos.md](discos.md)). Todo es opcional: con un `.dos` vacío el juego arranca
con lo que diga el `AUTOEXEC.BAT` de su carpeta y con los botones por defecto.

## Formato

Es el de DOSBox, así que se puede copiar casi tal cual un `dosbox.conf`:
secciones entre corchetes y `clave = valor` dentro. Mayúsculas o minúsculas, da
igual.

- `;` o `#` al principio de una línea, o detrás de un espacio, empiezan un
  comentario. En `[autoexec]` solo al principio de la línea, porque una orden
  de DOS puede llevar esos caracteres.
- Una línea que no se entiende se cuenta como error y esa opción se queda como
  estaba; el resto del archivo se aplica igual.

## Opciones

### `[cpu]`

| Clave | Valores | Qué hace |
|---|---|---|
| `cycles` | `max`, o un número | Velocidad de la CPU en miles de instrucciones por segundo, como en DOSBox. Se redondea al perfil más cercano de la tabla de abajo, salvo con `[video] vsync_lock = 1` o `2`: entonces se usa el número exacto (por ejemplo `1800`), hasta que elijas otro perfil en el menú. |
| `cpu_profile` | `0` … `5` | El perfil por su número, directamente. |
| `cycles_for` | `PROGRAMA número` | Una segunda velocidad solo para un programa que arranca el propio juego, y para lo que ese programa arranque; al salir de él vuelve la velocidad de antes. El nombre va sin carpeta: `PINBALL.EXE` solo vale para ese, y `PINBALL` vale para cualquier extensión. Para los lanzadores que llevan dos juegos que piden velocidades distintas: en **Pinball Fantasies Deluxe**, `cycles = 3000` y `cycles_for = PINBALL.EXE 2000` dejan Pinball Fantasies (F1, `PINBALL.EXE`) a 2000, como siempre, y Pinball Mania (F2, `PINBALL.COM`) a 3000. |
| `fpu` | `true` / `false` | El coprocesador matemático (x87). Con `false` el juego no lo tiene, como un 386 sin 387, y su código se devuelve al juego como memoria (ver «Memoria que se puede ganar» más abajo). Solo para juegos que no hacen cuentas con decimales: los que solo comprueban si hay coprocesador lo verán ausente y seguirán. Sin la clave vale `true`. |
| `jit` | `true` / `false` | El **traductor**: pasa el código del juego a código de la consola en vez de interpretarlo instrucción a instrucción. Solo sirve para los juegos de 32 bits (los de DOS/4GW): **Doom**, **Doom II**, **Heretic**, **Hexen** y **Dark Forces**, todos con `jit = true` y `jit_kb = 96` ([listo para copiar](#juegos-pesados-listos-para-copiar)). En los de 16 bits (Wolfenstein 3D, los pinball, los antiguos) no hace nada y ocupa memoria: no lo pongas. Sin la clave vale `false`. |
| `jit_kb` | `0`, o de `24` a `128` | Con `jit = true`, los KB de la memoria del juego que se usan para guardar el código traducido. Con `0` (lo que vale sin la clave) usa 48 KB que si no serían también del juego; con `96` Doom va más deprisa. |
| `overclock` | `0`, `1` o `2` | La velocidad del procesador de la consola mientras el juego está abierto, con los niveles de «Overclock CPU» de los ajustes de RETRO-GO: `1` es Medio (312 MHz en vez de 280) y `2`, Máximo (340 MHz). Al salir del juego vuelve sola a la de esos ajustes. Con `0`, lo que vale sin la clave, mandan ellos; y si piden más que el juego, también. Gasta más batería y calienta más: déjalo para los juegos que no llegan a su velocidad. Si tu consola lleva la tarjeta SD por los pines de la memoria flash, RETRO-GO no lo permite y no hace nada. |
| `flash_fast` | `0`, `1` o `2` | La velocidad a la que la consola lee su memoria flash mientras el juego está abierto, sin tocar la del procesador. RETRO-GO la lee a 64 MHz; con `1` va a 80 y con `2`, a 93. Solo se nota en los juegos que no caben en la memoria y tiran de la copia que se guarda en la flash, como **Doom**. `1` está dentro de lo que garantizan los fabricantes en todos los chips que hemos podido mirar; `2` no en todos (el Macronix de 64 MB normal promete 84), aunque RETRO-GO ya la pone a 97 y 104 con su «Overclock CPU». Antes de empezar comprueba que se lee igual, y si no, la deja como estaba. No hace nada si la consola ya va con «Overclock CPU» o si la tarjeta SD va por los pines de la flash. Con `0`, lo que vale sin la clave, no se toca. |

Perfiles (los mismos que el menú de retro-go, PAUSE/SET → CPU Speed):

| Nº | Perfil | `cycles` |
|---|---|---|
| 0 | Max (lo que dé la consola) | `max` |
| 1 | 8088 a 4,77 MHz (PC XT) | 330 |
| 2 | 286 a 8 MHz | 800 |
| 3 | 286 a 12 MHz | 1200 |
| 4 | 386SX a 16 MHz | 2500 |
| 5 | 386DX a 25 MHz | 4500 |

**Max no frena nada: la CPU va todo lo rápido que da la consola**, unas
5.500 k en el mejor caso (como un 386DX a unos 30 MHz). Es el perfil
«vitaminado» para los juegos pesados; uno fijo de 5500 no sumaría nada, porque
la consola no puede ir más deprisa que Max, y en las escenas pesadas da menos.
Por eso no hay perfiles por encima del 386DX 25: un `cycles` de 5500 o más es
Max, y un `cpu_profile` antiguo de 6 a 8 también pasa a Max.

Algunos juegos de la época fallan o van demasiado rápidos con una CPU rápida;
para esos, un perfil lento.

### `[dos]`

| Clave | Valores | Qué hace |
|---|---|---|
| `xms` | `true` / `false` | Memoria XMS (4 MB con `true`). |
| `ems` | `true` / `false` | Memoria EMS (1 MB con `true`). |
| `mscdex` | `true` / `false` | Con `true`, el juego encuentra el programa del CD (MSCDEX) con una unidad D: vacía, sin poner `[cd]` y sin gastar memoria. Para los juegos que solo comprueban que esté y tienen sus datos en C:, como **Pinball Mania** (F2 en Pinball Fantasies Deluxe). Con `[cd]` a las mesas les faltaba memoria y no arrancaban. |
| `xms_kb` | KB | XMS con un tamaño concreto. |
| `ems_kb` | KB, múltiplo de 16 | EMS con un tamaño concreto. |
| `ems_version` | `32` / `40` | Versión de EMS que se anuncia (3.2 si no se pone). **Master of Orion** necesita `40`, y además `[video] vga_pages = 2` (con la de por defecto la elección de estandarte se pinta encima de la de raza y el mapa de la galaxia sale negro; con `3`, hasta el menú sale en franjas) y `[gamepad] mouse = on` (la partida se maneja con el ratón). |
| `conv_kb` | `64` a `640` | Memoria convencional, en KB (640 si no se pone). Nuestro DOS deja más memoria libre que un PC de verdad y algún juego lo comprueba al revés. **California Games**: `conv_kb = 600`, o dice "YOU NEED MORE MEMORY". |
| `hold_clock` | `true` / `false` | Si el reloj del juego se para mientras la consola espera a la tarjeta (`true` si no se pone). Parado, un juego que mueve cosas según el tiempo no ve saltos enormes al cargar: **Dark Forces** lo necesita, o el personaje muere al entrar en la misión. Pero la música que sigue sonando durante una carga se arrastra: **Dune II** prepara la intro mientras acaba la melodía del logo de Westwood, y con `true` su reloj iba al 64 % y las últimas notas se alargaban; con `hold_clock = false`, al 97 % (consola, 2026-12-21). Con `false` las cargas además se cortan en trozos para que la música siga sonando entre ellos: también ayuda a **Wolf3D** en la pantalla «GET PSYCHED». |

### `[sblaster]`

El núcleo trae dos tarjetas de sonido fijas y estas dos claves solo sirven
para **quitarlas**:

| Clave | Valores | Qué hace |
|---|---|---|
| `oplmode` | `none` para quitarlo; cualquier otra cosa lo deja | El chip FM (OPL): la música AdLib y la parte FM de la Sound Blaster. |
| `sbtype` | `none` para quitarla; cualquier otra cosa la deja | La Sound Blaster (voces y efectos digitalizados). Sin ella tampoco se anuncia la variable `BLASTER`. |
| `oplrate` | Hz; sin poner o menos de 37287 (p. ej. `22050`) = **media frecuencia**; `44100`, `48000` o `49716` = completa | A qué frecuencia se sintetiza la música FM. **Desde el 2026-12-06 lo predeterminado es media frecuencia**: no hace falta poner nada, y quien quiera la música completa en un juego pone `oplrate = 49716`. A media frecuencia el juego va más rápido (Wolf3D: +8–11 % de fotogramas en la consola) y la música suena algo más apagada: mismo tono y mismo ritmo, pero sin la octava más aguda. |
| `lowcut` | `true` / `false` | Quita también al sonido digital los graves que el altavoz de la consola no puede dar (por debajo de unos 140 Hz); la música FM ya va siempre sin ellos. `false` si no se pone, porque las voces gustaron más enteras. Para juegos con la música digitalizada y mucho bajo que petardean con el volumen alto, como Pinball Illusions. También se cambia jugando, para oír la diferencia: PAUSE/SET, Options, «Speaker bass» (`Off` = sin esos graves); queda guardado para ese juego. |
| `hiss_filter` | `true` / `false` | Quita al sonido digital los agudos por encima de 4 kHz, que es donde está el soplido de la música de 8 bits; la música FM y el altavoz del PC conservan los suyos. `false` si no se pone: con él, las voces y los efectos suenan algo más apagados. También se cambia jugando: PAUSE/SET, Options, «Hiss filter»; queda guardado para ese juego. |

Los nombres son los de DOSBox para que un `.cfg` copiado de allí funcione,
pero aquí no se elige modelo: `sb16`, `sbpro2`, `opl3`… valen lo mismo que no
poner nada. Sin estas claves están las dos tarjetas.

La Sound Blaster es una **Sound Blaster 16** (DSP 4.05) en la configuración
estándar, la que casi todos los juegos proponen por defecto:

| Ajuste | Valor |
|---|---|
| Puerto | 220 |
| IRQ | 5 |
| DMA (8 bits) | 1 |
| DMA (16 bits) | 5 |

Es decir, `BLASTER=A220 I5 D1 H5 T6`. Si el instalador o el `SETUP` del juego
pregunta, elige Sound Blaster (o Sound Blaster 16) con esos valores, y AdLib
para la música si la ofrece aparte.

Una tarjeta quitada no responde, como una ranura vacía, y el juego pasa a la
siguiente que conozca (normalmente el altavoz del PC). Sirve para juegos que se
cuelgan o suenan mal con una de ellas.

### `[video]`

| Clave | Valores | Qué hace |
|---|---|---|
| `vga_pages` | `0` a `3` | Memoria de vídeo extra para los juegos que usan el modo VGA «sin encadenar» (Mode X/Y). Sin la clave vale `1`, que va bien para casi todos. `2` le da tres pantallas completas (Wolfenstein 3D), a cambio de algo de memoria del juego. `3` es para los juegos que **desplazan la pantalla por toda la memoria de vídeo**, como **Epic Pinball**: sin ella la mesa sale doble, con rayas negras o en negro por abajo. También **Aces Over Europe**, que cambia entre páginas de 16.384: sin ella el intro y el fondo del menú salen rojos con estrías, y **History Line**, que las separa igual: sin ella salen rayas en un logotipo y el menú principal descolocado. El modo de 640x480 y 16 colores no necesita la línea: toma toda la memoria él solo. Sin la clave, el núcleo se da cuenta por sí mismo de que un juego necesita `3`: lo apunta en los ajustes de ese juego y sale un aviso. Si pasa al principio, el juego se reinicia solo ya con toda la memoria; si pasa más tarde (o tras cargar una partida del menú de RETRO-GO), se arregla la próxima vez que se abra. Con la clave puesta manda lo escrito. |
| `vga_stride` | `16000` a `20480` | Tamaño de cada página de pantalla en modo VGA «sin encadenar» (Mode X/Y), en posiciones de memoria. El núcleo lo aprende solo al ver al juego cambiar de página dos veces, pero hasta entonces supone el de Wolfenstein 3D (`16640`); lo que el juego pinte antes queda descolocado. Con `16384` además se usa la memoria de vídeo plana (como `vga_pages = 3` pero sin gastar otra página: hace falta `vga_pages = 2`). **Doom**: `vga_stride = 16384` arregla la barra de estado, que si no sale con rayas o sin fondo al empezar cada nivel (desde el 2026-12-04 ya no cuesta velocidad: las lecturas de pantalla lentas solo se activan mientras el juego lee la pantalla). Sin la clave, `16640`. |
| `vga_hz` | `50` a `75` | Frecuencia del retrazado vertical que ve el juego. Sin la clave vale `70`, como una VGA real. La pantalla va a 60 Hz: con `60`, un juego que dibuja un fotograma por retrazado (Epic Pinball) se mueve más uniforme, pero va un poco más lento. |
| `vsync_lock` | `0` a `4` | Con `1`, la pantalla de la consola pasa a la frecuencia de `vga_hz` y cada refresco lleva exactamente un fotograma del juego: el movimiento queda uniforme del todo, sin ralentizar el juego. Con `3` igual, pero la imagen se copia un cuarto de fotograma antes del retrazo, para los juegos que borran y redibujan sus objetos justo después del retrazo (con `1` salen a medias o desaparecen, salvo en el modo de 256 colores por planos, donde `1` también se adelanta); además se pinta siempre al acabar la pantalla, nunca a media imagen aunque el juego la desplace, y el segundo búfer de pantalla se presta al juego como memoria (18 páginas más). Con `4`, igual que `3` pero sin prestar el segundo búfer: para los juegos que cambian la paleta muchas veces por segundo, a los que un solo búfer les cuesta un refresco por cada cambio. Con `2` no se sincroniza nada: se usa el `cycles` exacto si hay uno fijo, y el segundo búfer de pantalla se presta al juego como memoria (18 páginas más), también con `cycles = max`. Es lo que conviene a los juegos que no caben en memoria: **Doom** con `vsync_lock = 2` pasa de 135 a 153 páginas y de ~1,0 a ~1,3 millones de instrucciones por segundo dentro del nivel (consola, 2026-12-03). Los tres necesitan una velocidad fija en `[cpu] cycles` (no `max`), que se usa exacta. Sin la clave vale `0`. **Pinball Fantasies**: `cycles = 1600`, `vga_hz = 70`, `vsync_lock = 3`. **Pinball Dreams**: `cycles = 2600`, `vga_hz = 70`, `vsync_lock = 4`, `retrace_skip = 1` (la mesa avanza a 70 pasos por segundo, velocidad real, consola, 2026-12-08; con `vga_hz = 60` va lento, porque el juego avanza un paso por retrazado; con `1` la bola va a saltitos junto a los flippers). **Pinball Dreams 2**: `cycles = 3600`, `vga_hz = 70`, `vsync_lock = 4`, `retrace_skip = 1` (unos 40 pasos por segundo de 70: con sonido AdLib el juego gasta casi un tercio de la CPU en el sonido y la consola no da para más). Los dos cambian la paleta unas 23 veces por segundo: con `3` el núcleo acaba devolviendo el segundo búfer solo, pero esa devolución en plena partida es un parón de 0,3 s; con `4` no se presta nunca. **Pinball Fantasies Deluxe**: lo mismo que Pinball Fantasies, y `[dos] mscdex = true` para Pinball Mania. Pinball Mania pide más CPU de la que da la consola (unos 3 millones de instrucciones por segundo en la mesa Tarantula): a `cycles = 2000` su reloj va casi a tiempo real pero pinta unos 16 pasos por segundo, a 3000 unos 20, y a 4000 todo el juego va más lento (consola, 2026-12-09); con `[cpu] cycles_for` cada juego lleva su velocidad. |
| `retrace_skip` | `0` o `1` | Con `1`, cuando el juego se queda en un bucle esperando el retrazado vertical, el núcleo salta esa espera en vez de ejecutarla: al juego le parece que el tiempo ha pasado, pero no gasta CPU. También salta la espera más simple que hay: un bucle que solo comprueba un byte de memoria hasta que una interrupción lo cambie. Sirve para juegos que se pasan buena parte de cada fotograma esperando, como **Pinball Dreams 2**, y permite darles una velocidad más alta en `[cpu] cycles`. También **Jazz Jackrabbit** (con `cycles = 2500`, de 29 a 47 imágenes por segundo en el primer nivel) y **Pinball Illusions** (con `cycles = 2000`, la mesa va a su velocidad en vez de a dos tercios); medido en la consola el 2026-12-27. Sin la clave vale `0`. Solo funciona con una velocidad fija (no con `max`). |

Si la pones, el núcleo no le quita esa memoria aunque el juego vaya justo de
RAM: has elegido la imagen para ese juego. Si un juego carga más lento con
ella, quítala.

### `[autoexec]`

Qué programas se arrancan. No es un archivo `.bat` completo: el núcleo trae
su propio DOS, así que de esta sección toma dos cosas:

- `cd <carpeta>` (o `cd\carpeta`): el directorio de trabajo.
- Cualquier otra línea es un programa a ejecutar, con sus parámetros. La
  última es el juego; las anteriores se ejecutan antes, en orden, y cada una
  empieza cuando la anterior termina o se queda residente (si una no existe, se
  salta). Sirve para cargar un
  driver residente antes del juego, por ejemplo el `SOUND.COM` de AdLib que
  pide Rick Dangerous II:

  ```ini
  [autoexec]
  sound
  rick2
  ```
- `imgmount d JUEGO.iso -t iso` (o `-t cdrom`) pone el CD: ver [`[cd]`](#cd).
- `mount`, otros `imgmount`, `echo`, `cls`, `pause`, `exit`, `set`, `keyb`, `c:`…
  se ignoran sin dar error, para poder pegar un `[autoexec]` de DOSBox.

Sin `[autoexec]` manda el `AUTOEXEC.BAT` de la carpeta del juego.

Lo mismo se puede escribir con claves sueltas, en cualquier sección:
`entry` (el programa), `args` (sus parámetros), `cwd` (la carpeta), `pre`
(con `entry`: programas a ejecutar antes, separados por `;`, p. ej. `pre = sound`) y
`use_cmdtail` (`true`/`false`: si se pasan los parámetros que traiga el
`AUTOEXEC.BAT` del juego cuando el `.cfg` no pone ninguno).

### `[cd]`

Unidad de CD-ROM. El juego ve una unidad **D:** con el disco puesto, y el
MSCDEX que la anuncia, igual que en un PC con lector de CD.

| Clave | Valores | Qué hace |
|---|---|---|
| `image` | nombre de archivo | La imagen del disco: un `.iso`, o el `.cue` de una pareja `.cue`/`.bin`. Se busca en la carpeta del juego (`C:`, con subcarpetas: `CD/JUEGO.iso`), luego solo el nombre en esa carpeta, y si no está, junto al `.dos` (`/roms/dos/`); con una `/` delante, ruta completa de la tarjeta. |

```ini
[cd]
image = MIJUEGO.cue
```

Vale también la línea de DOSBox en `[autoexec]`, tal cual:
`imgmount d C:\CD\MIJUEGO.cue -t iso`. La ruta se lee dentro de `C:`, la
carpeta del juego; si ahí no está (una ruta del PC, como en DOSBox), se busca
solo el nombre del archivo, en la carpeta del juego y luego en `/roms/dos/`.

- El CD es **de solo lectura**, como uno de verdad.
- Lo normal es instalar el juego en su carpeta (C:) y dejar en el CD los datos
  grandes (vídeos, voces, músicas). También se puede arrancar un programa del
  CD: una línea `d:` antes del programa (ver
  [Unidades](#unidades-a-y-d-núcleo-de-carpetas)).
- Las pistas de **audio del CD no suenan** (el juego cree que suenan).
- Imágenes `.bin` de datos MODE1 o MODE2 (las de PlayStation no, claro).
- Ocupa unos 6,5 KB de memoria, que **solo pierden los juegos que ponen
  `[cd]`**: sin la clave, esa memoria es del juego.

### Unidades `A:` y `D:` (núcleo de carpetas)

En `[autoexec]`, con las palabras de DOSBox:

| Línea | Qué hace |
|---|---|
| `mount a DISCOS\DISCO1` | La unidad `A:` es esa carpeta, dentro de la del juego. Es la clave `floppy`. La tecla verde **`A:`** del teclado en pantalla cambia `A:` a otra carpeta al lado (`DISCO2`, `DISCO3`…): el «inserte el disco 2» de un instalador. |
| `d:` / `a:` | El programa arranca en esa unidad: un instalador del CD o de los disquetes. Un `cd` detrás se queda en ella. |

```ini
[autoexec]
mount a DISCOS\DISCO1
a:
INSTALL
```

`A:` no tiene directorio actual propio: siempre está en su raíz. Sin
`mount a`, `A:` es lo mismo que `C:`, como hasta ahora.

### `[gamepad]`

| Clave | Valores | Qué hace |
|---|---|---|
| `up` `down` `left` `right` (o `arriba` `abajo` `izquierda` `derecha`), `a`, `b`, `time`, `start` (o `x`), `select` (o `y`) | nombre de tecla, o hasta 3 con `+` | Qué tecla del PC manda cada botón. `game` no se puede cambiar: abre el teclado en pantalla. Lista de nombres: [`input/06-gamepad-keys.md`](input/06-gamepad-keys.md). |
| `repeat` | `on` / `off` | Repetición al mantener un botón pulsado (por defecto `on`). |
| `mouse` | `on` / `off` | Ratón: la cruceta mueve el puntero y A/B son los botones izquierdo y derecho (salvo que los cambies). Si además asignas la cruceta (`up`, `down`, `left`, `right`), la cruceta sigue siendo esas teclas y el ratón se maneja desde el teclado en pantalla (GAME dos veces): para juegos que se juegan con teclado y usan el ratón en los menús, como **Dark Forces**. |
| `joystick` | `on` / `off` | Un joystick en el puerto de juegos: la cruceta es la palanca, B su primer botón y A el segundo (salvo que les pongas otra cosa; `joy1` y `joy2` ponen un botón suyo donde quieras). Apagado, los programas no encuentran ninguno. Si el juego pide calibrarlo, mantén la cruceta en la esquina que diga y pulsa el botón. |

**Flechas y teclas grises.** `up`, `down`, `left`, `right`, `home`, `end`, `pgup`, `pgdn`, `ins` y `del` (y sus nombres en español) se envían como las teclas grises de un teclado de 101 teclas, con su prefijo `E0`, que es lo que algunos juegos exigen (Pinball Fantasies solo tira del muelle así). `kp0`…`kp9` son las mismas teclas del teclado numérico, sin prefijo, por si un juego antiguo las quiere así.

## Juegos pesados, listos para copiar

Para los de DOS/4GW: Doom, Doom II, Heretic, Hexen y Dark Forces.

```ini
[cpu]
cycles = max
jit    = true         ; el traductor
jit_kb = 96

[dos]
xms_kb = 8192         ; 8 MB de memoria extendida
ems    = false

[video]
vga_pages  = 2        ; solo Doom y Doom II
vsync_lock = 2
vga_stride = 16384    ; solo Doom y Doom II
```

- `vsync_lock = 2` le presta al juego el segundo búfer de pantalla como memoria
  (18 páginas más).
- **Doom y Doom II** necesitan `vga_stride = 16384`: sin ella la barra de estado sale con
  rayas o sin fondo al empezar cada nivel. Cuesta en torno a un 10 % de
  velocidad.
- **El traductor** (`jit`) hace mucho más rápidos Doom, Doom II, Heretic y Hexen.
  Dark Forces gana menos: de un 15 a un 20 % andando. Deja `jit_kb = 96`; con menos se vacía sin parar.
- La primera vez van más lentos, hasta que hacen sus copias en la memoria flash
  de la consola. Vuelve a pasar si otro emulador la ha usado entre medias.

## Memoria que se puede ganar

Partes del núcleo que un juego puede no necesitar. Si su `.cfg` las quita, el
código de esas partes se le da al juego como memoria, en páginas de 4 KB. Van
en una pila y **solo se libera una si también se liberan todas las de detrás**:

| Orden | Parte | Se quita con | Tamaño |
|---|---|---|---|
| 6 (siempre fuera si no se pide) | Traductor | no poner `[cpu] jit` | 49 KB |
| 5 (siempre fuera si no se pide) | Unidad de CD | no poner `[cd]` | 7 KB |
| 4 | EMS | `[dos] ems = false` | 3,3 KB |
| 3 | Sound Blaster | `[sblaster] sbtype = none` | 3,7 KB |
| 2 | Coprocesador | `[cpu] fpu = false` | 5 KB |
| 1 | XMS | `[dos] xms = false` | 3,1 KB |

Un juego con el traductor (`jit = true`) se queda por tanto con todas las demás,
las use o no.

Páginas que tiene el juego (medido en el emulador del PC con Alley Cat,
2026-12-24):

| Qué dice el `.cfg` | Páginas |
|---|---|
| Nada | 172 |
| `ems = false` | 173 |
| `ems = false` y `sbtype = none` | 174 |
| `ems`, `sbtype` y `fpu = false` | 175 |
| Las cuatro | 176 |
| `jit = true` | 138 |

Los 640 KB de un PC son 160 páginas: a un juego antiguo le caben enteros sin
quitar nada. Las cuatro líneas solo merecen la pena en un juego que use mucha
memoria extra (XMS o EMS) y no necesite alguna de esas partes. Uno que necesita
la Sound Blaster (los pinball) solo puede quitar el EMS. Quitar algo que el
juego sí usa lo deja sin esa parte, igual que en un PC que no la tuviera.

## Opciones de los propios juegos (sonido, vídeo…)

Esto ya no es del emulador sino de cada juego: muchos se configuran con una
letra o una palabra detrás del nombre del ejecutable, o con un programa de
instalación. Aquí se ponen en `[autoexec]` (por ejemplo `monkey a`).

- **Juegos de LucasArts de la época (Monkey Island 1, Loom, Indiana Jones…)**:
  una letra detrás del ejecutable elige la tarjeta de sonido: `a` = AdLib,
  `r` = Roland MT-32 (no está emulada: sin música), `i` = altavoz del PC. Sin
  letra, el juego busca la tarjeta solo. Con una Sound Blaster se usa `a`: la
  música de estos juegos es FM, y la Sound Blaster lleva el mismo chip que la
  AdLib.
- **Juegos con programa de configuración** (`SETUP.EXE`, `INSTALL.EXE`,
  `SOUND.EXE`…): pon ese programa en `[autoexec]`, arráncalo una vez, elige la
  tarjeta (AdLib, o Sound Blaster en 220h / IRQ 5 / DMA 1), y luego vuelve a
  poner el programa del juego: la elección queda guardada en su carpeta.
- **Para saber qué opciones tiene un juego**: el manual o el `README`/`LEEME`
  de su carpeta.

Qué emula este núcleo: AdLib, Sound Blaster (220h, IRQ 5, DMA 1, DMA alto 5:
`BLASTER=A220 I5 D1 H5 T6`, que el juego ya encuentra puesto) y altavoz del
PC. No emula Roland MT-32, Gravis Ultrasound ni Tandy/PCjr.
