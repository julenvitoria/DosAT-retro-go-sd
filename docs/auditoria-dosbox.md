# Auditoría: lo que DOSBox-X atiende y nosotros no

2026-12-12. Comparación de las funciones de DOS y BIOS que atiende DOSBox-X
(commit `05b0cfa`, 2026-12-08) con las de nuestro núcleo (rama `dosbox`, sobre
`eip-host` 6525ca5). La saca `scripts/dosbox_coverage.py`, que lee el código
de los dos lados y compara las etiquetas `case` de cada servicio; aquí está
leída y ordenada. La prioridad y la frecuencia de uso son una estimación, no
una medición.

## Resumen

| Servicio | DOSBox-X | Nosotros | Faltan |
|---|---|---|---|
| INT 21h DOS | 116 | 67 | 49 |
| INT 21h AH=44h IOCTL | 13 | 4 | 9 |
| INT 10h vídeo (nivel superior) | 43 | 20 | 23 |
| INT 10h AH=10h / 11h / 12h | 19 / 15 / 9 | 11 / 1 / 3 | 8 / 14 / 7 |
| INT 16h teclado | 19 | 8 | 11 |
| INT 15h sistema | 20 | 7 | 13 |
| INT 1Ah reloj | 13 | 6 | 7 |
| INT 67h EMS | 25 | 17 | 8 |
| XMS | 22 | 18 | 4 |
| INT 33h ratón | 57 | 14 | 43 |
| INT 2Fh multiplex | 39 | 2 (43xx, 15xx) | 37 |

**Muchas de las que faltan no hacen falta en un juego.** Son de japonés
(DOS/V, JEGA, PC-98), de red, de impresora, de nombres largos de Windows 95, de
la BIOS del PCjr/Tandy, de PCI, o extensiones privadas de DOSBox-X. Están
apartadas al final.

**Qué pasa hoy con una que falta.** INT 21h: el juego recibe «función no
válida» (CF=1, AX=1); muchos lo toleran y otros no. Ratón: la función se
acepta y no hace nada. BIOS: el juego recibe sus propios registros de vuelta.

## Estado tras la prioridad 1 (rama `dosbox`)

Hecha casi entera. Después de este bloque el script daba: INT 21h 91 de 116,
IOCTL 9 de 13, INT 10h 21 de 43, INT 15h 10 de 20, EMS 23 de 25, XMS 22 de 22.

- **Hecho**: todas las de INT 21h de la lista; IOCTL `08h`, `09h`, `0Ah`,
  `0Bh`, `0Eh`; INT 10h `0Dh`, `10h` (`13h`, `18h`, `19h`, `1Ah`, `1Bh`),
  `11h` (`30h` con todas sus fuentes; las cargas se aceptan pero no cambian
  lo que pintamos, porque el modo texto usa su propia fuente de 4×8), `12h`
  (`30h`-`36h`); XMS 3.0 entera (la versión que anunciamos pasa a 3.00); EMS
  `51h` (solo crece si hay hueco justo detrás), `52h`, `54h`, `58h`, `59h`,
  `5Ah`; INT 15h `90h`, `91h` y `E801h` (esta era de prioridad 2).
- **Sin hacer** entonces: INT 15h `84h`, `C3h` y `4Fh`. Después (2b): `84h`
  y `4Fh` hechas en `SYS15`; `C3h` ya contestaba como DOSBox-X (CF=1,
  AH=86h). Tras la 2b el script da INT 21h 98, IOCTL 13 de 13, INT 15h 13,
  ratón 31.
- **Coste**: unos 4,3 KB de código, es decir, un marco de página menos para el
  juego (153 → 152). Lo que se mueva a módulos lo recupera.
- **Pruebas**: `tests/test_dosbox_p1.py` (programa x86 en
  `tests/guest/dosbox1.asm`) prueba las de DOS y vídeo, con los fallos que un
  juego mira (crear un fichero que ya existe da 50h; borrar dos veces el mismo
  directorio da 03h, y `59h` lo repite). La `0Ah` no tiene prueba, porque
  espera teclas.

## Prioridad 1: frecuentes en juegos y baratas (C pequeño, tests sintéticos)

**INT 21h**
- `39h` crear directorio y `3Ah` borrar directorio: instaladores y juegos que
  crean una carpeta para las partidas guardadas.
- `57h` leer y fijar la fecha y hora de un fichero: instaladores, compresores,
  algunos juegos al guardar.
- `5Ah` crear fichero temporal, `5Bh` crear fichero nuevo (falla si existe).
- `0Ah` entrada de teclado con búfer: aventuras de texto y juegos que piden un
  nombre con DOS.
- `59h` información extendida del último error: la usan las librerías de C al
  fallar algo.
- `67h` fijar el número de handles: la llaman al arrancar muchos programas
  hechos con C de Borland y Watcom.
- `68h` y `6Ah` volcar un fichero a disco (en nuestro caso, `f_sync`).
- `6Ch` abrir o crear extendido: programas de DOS 4 en adelante y de 32 bits.
- `1Bh`/`1Ch` información de unidad, `1Fh`/`32h` bloque de parámetros de
  unidad: juegos que miran el espacio libre o el tipo de disco.
- `2Bh`/`2Dh` fijar fecha y hora (aceptar sin más), `2Eh`/`54h` indicador de
  verificación, `37h` carácter de opción (`/`), `60h` nombre completo de una
  ruta, `65h`/`66h` tablas de país y página de códigos (librerías de C).
- `5Ch` bloquear una zona de un fichero: contestar «bien», no hay otro
  programa que compita.

**INT 21h AH=44h IOCTL**: `08h` ¿unidad extraíble?, `09h` ¿unidad remota?,
`0Ah` ¿handle remoto?, `0Eh` mapa de unidades lógicas. Respuestas fijas.

**INT 10h**
- `AH=11h` fuentes de texto: las de ROM (`01h`-`04h`, `12h`, `14h`,
  `22h`-`24h`), para los modos de 43/50 líneas. Cargar una fuente propia
  (`00h`/`10h`) y elegir dos a la vez (`03h`) está desde el 2026-12-17 en 80
  columnas (docs/08); la información de fuente (`30h`), antes.
- `AH=12h` funciones alternativas: `BL=30h` líneas de resolución, `31h`, `33h`,
  `34h`, `36h` (apagar o encender la pantalla).
- `AH=10h`: `13h`/`1Ah` páginas de la paleta DAC, `1Bh` paso a grises, `18h`
  máscara de píxel.
- `0Dh` leer un píxel en modo gráfico.

**XMS 3.0**: `88h`, `89h`, `8Eh`, `8Fh`, las versiones de 32 bits de consultar,
reservar, información y redimensionar. Las usan algunos extensores de DOS.

**EMS**: `51h` redimensionar un bloque, `58h` lista de páginas físicas, `59h`
información de hardware, `5Ah` reservar páginas en bruto, `52h`/`54h`.

**INT 15h**: `84h` joystick por la BIOS, `90h`/`91h` avisos de dispositivo
ocupado (contestar sin más), `C3h`, `4Fh`.

## Prioridad 2: frecuentes pero con más trabajo

- **Ratón `0Ch`/`14h`/`18h`, rutina del juego.** (Hecho: `0Ch` y `14h`;
  ver «Módulos».) El juego registra una rutina
  propia para que el driver la llame en cada clic o movimiento. La aceptamos
  pero nunca la llamamos (`x86_mouse.h` explica por qué), así que un juego
  que dependa de ella no ve clics. Necesita que el núcleo llame código del
  juego desde una interrupción, como ya hacemos con el temporizador.
- **Ratón, resto**: forma del cursor (`09h`/`0Ah`, los juegos que dejan dibujar
  el cursor al driver), sensibilidad (`0Fh`, `13h`, `1Ah`), guardar y
  restaurar estado (`16h`/`17h`), páginas (`1Dh`/`1Eh`), información
  (`25h`-`27h`, `2Ah`, `31h`), activar y desactivar el driver (`1Fh`/`20h`).
- **INT 15h `E801h`/`8Ah`** tamaño de memoria extendida: extensores de DOS.
- **INT 2Fh**: `1680h` (el programa avisa de que está ocioso: contestar),
  `4A01h`/`4A02h` (memoria alta, DOS 5), `1600h` (¿hay Windows?), `1000h`
  SHARE. Varias ya funcionan sin tocarlas, porque «registros sin cambiar»
  significa «no instalado».

## Prioridad 3: proyectos aparte

- **VESA (INT 10h `AH=4Fh`)**: juegos SVGA de 640×480 y más. No es solo la
  BIOS: hace falta otra tarjeta de vídeo emulada y otro modo de pintar.
- **VCPI (EMS `DEh`)**: el protocolo de los extensores de DOS que conviven con
  EMS. Va ligado al modo protegido y a la paginación 386, que está aparcada
  para el final.

## Apartadas: no hacen falta en juegos

- Japonés y PC-98: INT 10h `50h`-`52h`, `82h`-`88h`, `DBh`; INT 16h `50h`,
  `51h`, `55h`, `DBh`; EMS `70h`; INT 21h `63h`.
- Extensiones privadas de DOSBox-X: INT 10h `F0h`-`FFh`; INT 16h `F0h`-`F6h`.
- Red e impresora: INT 21h `5Dh`-`5Fh`, `61h`, `64h`; INT 2Fh
  `B8xxh`.
- Windows 95 y nombres largos: INT 21h `71h`, `73h`; INT 2Fh `16xxh`, `17xxh`.
- CP/M y FCB obsoletas: INT 21h `6Dh`-`6Fh`.
- PCjr/Tandy y PCI: INT 1Ah `80h`-`85h`, `B1h`.
- APM, ratón PS/2 por la BIOS, lápiz óptico: INT 15h `53h`, `C2h`, `C4h`;
  INT 10h `04h`; ratón `0Dh`/`0Eh`. La `C2h` y la `C4h` ya reciben la
  respuesta por defecto del núcleo, «no soportada» (CF=1, AH=86h), que es
  lo que da DOSBox-X sin ratón PS/2.

## Cómo implementarlas

- Cada función, traducida del código de DOSBox-X a nuestras estructuras (el
  núcleo es GPL v2 desde `67f924c`), con su test en `tests/`.
- Las de prioridad 1 que se llaman a menudo, dentro del núcleo; las raras, en
  módulos fuera del núcleo que se cargan la primera vez que un juego las pide.

## Módulos (hecho, rama `dosbox`)

- Cuatro módulos en `/cores/dosat/`: `DOS21` (las de INT 21h e IOCTL de la
  prioridad 1, 2.344 B), `FCB` (las llamadas de fichero tipo CP/M, 0Fh-16h,
  21h-24h, 27h/28h; 1.416 B), `EMS40` (EMS 4.0 `51h`-`54h`, `58h`, `59h`;
  768 B) y `VBIOS` (INT 10h `0Dh` y `101Bh`; 232 B). En el núcleo se quedan
  la búsqueda FCB (11h/12h, la usan los cargadores de MicroProse en cada
  arranque), los mapas y movimientos de EMS 4.0 (`4Eh`/`4Fh`/`50h`/`57h`, que
  los juegos llaman sin parar) y XMS 3.0 (comparte el código de la 2.0).
- Prioridad 2 (2026-12-13): `MOUSE2` (ratón: guardar y restaurar estado
  `16h`/`17h`, página `1Dh`/`1Eh`, desactivar y activar `1Fh`/`20h`,
  información `25h`, límites `26h`/`31h`, máscaras `27h`, punto activo `2Ah`;
  472 B) y `MUX` (INT 2Fh `1680h`, y `4A01h`/`4A02h` con «HMA ocupada»,
  BX=0; 72 B). La `14h` del ratón (cambiar la rutina del juego) va en el
  núcleo, junto a la `0Ch`, en RAM_UC: no cuesta marcos. La `0Ch` ya
  funcionaba (desde el arreglo del ratón de Dark Forces); la auditoría la
  daba por pendiente porque se atiende fuera del `switch`. Siguen sin hacer
  la `18h` (rutinas alternativas) y las formas del cursor, que no cambian
  nada porque el driver no dibuja cursor. Ahora hay 6 módulos y 5.448 B
  ocupados; la tabla de claves bajó a 4 B por clave para no perder el
  marco 153.
- Prioridad 2b (2026-12-13), todo como lo contesta DOSBox-X:
  - INT 21h: las funciones nulas `18h`, `1Dh`, `1Eh`, `20h`, `61h` y `6Bh`
    (AL=0); `69h`, número de serie del disco; e IOCTL `02h`/`03h` (canal de
    control de EMMXXXX0, la forma de detectar EMS de algunos programas),
    `0Dh`/`11h` (parámetros del disco y media ID, sacados del volumen
    montado). Con esto la IOCTL queda completa (13 de 13).
  - Ratón: `11h` (comprobar la rueda), `1Ah`/`1Bh` (sensibilidad: la `1Bh`
    sale del núcleo y ahora devuelve lo que se guardó) y `22h`/`23h`
    (idioma). Las que siguen «faltando» (`0Fh`, `10h`, `12h`, `13h`, `18h`,
    `19h`, `1Ch`, `28h`-`35h`, `4Dh`, `6Dh`) DOSBox-X tampoco las hace o no
    cambian nada sin un cursor dibujado por el driver; ya se aceptan igual.
  - Módulo nuevo `SYS15`: INT 15h `84h` (joystick por la BIOS: «no hay»,
    con AL=F0h, botones sin pulsar; antes el juego leía basura en AL),
    `8Ah` (memoria extendida en 32 bits) y `4Fh` (interceptar teclado).
  - Claves por rangos de AH (`X86_MOD_KEY_RANGE`): una clave de 4 B por
    tramo seguido de funciones, en vez de una por función. Se probó antes
    una sola clave por vector, pero cargaba el módulo con cualquier sondeo
    que no atiende (el de VCPI de DOS4GW, INT 67h DEh; el de VESA), y la
    primera carga quita al juego los 2 marcos del hueco. Los rangos nombran
    solo lo que el módulo contesta. La tabla bajó de 63 claves a 35.
- Lote pequeño (2026-12-13), traducido de DOSBox-X:
  - `DOS21`: INT 21h `03h`-`05h` (puerto serie e impresora: no hay, no se
    hace nada) y `26h` (crear PSP en DX con el tamaño, los handles y la
    línea de órdenes del actual; el PSP actual no cambia).
  - `FCB`: `17h`, renombrar con FCB, con comodines en el nombre viejo y en
    el nuevo (`TES?.INI` a `REN.*`), todos los ficheros que casen.
  - `VBIOS`: INT 10h `1Ch`, tamaño, guardar y restaurar el estado de vídeo
    (registros VGA, datos de la BIOS y DAC, con el formato de DOSBox-X). Los
    cuatro latches de planos no se guardan: el núcleo guarda un puntero, no
    sus bytes.
  - Con esto INT 21h queda en 103 de 116.
- Todos caben a la vez en un hueco fijo de 8.208 B al final de RAM_EMU
  (8.200 B ocupados tras el lote pequeño; el siguiente módulo que crezca
  obligará a ampliar el hueco): cada uno se enlaza en su propia posición, así que un
  juego que alterne dos módulos los lee de la SD una sola vez. Mientras no
  hace falta ninguno, el hueco son 2 páginas más para el juego.
- Resultado: el juego vuelve a tener 153 marcos, los mismos que antes de la
  prioridad 1. Es decir, la prioridad 1 ya no cuesta memoria.
- Probado en la consola (2026-12-13): sin los ficheros el juego recibe
  «función no válida»; con ellos, `MODCALL` carga DOS21, FCB y VBIOS (tres
  lecturas, cinco llamadas, los tres residentes a la vez) y el juego tiene
  150 marcos libres en la consola, uno más que antes de estos módulos.
  Wolfenstein 3D arranca igual y no carga ninguno.
- Diseño en `x86_mod.h`; herramientas en `TOOLING.md` (`mod_pack.py`).
- Pruebas: `tests/test_mod.py` (nivel 1, el cargador, dos sitios buenos y
  cinco rechazos), `tests/test_mod_retrogo.py` (nivel 2, el módulo leído de
  la SD en gwemu, y sin él como control), y las funciones de cada módulo en
  `test_dosbox_p1.py` (vídeo), `test_ems.py` (fase E) y `test_dos.py` (FCB).

## Procesador y coprocesador (2026-12-29, rama `dosbox-procesador`)

`scripts/dosbox_compare.py --only cpu,fpu`: 715 formas de instrucción y 152 del coprocesador,
cada una desde 24 estados al azar, con registros, indicadores, memoria y excepciones
comparados con DOSBox-X. Quedan 4 distintas, todas miradas.

| Qué | Antes | Ahora |
|---|---|---|
| ENTER con niveles, BOUND (dirección del fallo), PUSH/POP y MOV de segmentos que no existen, MOV CS | distinto | igual |
| Instrucciones que no existen (#UD): grupos FE/FF, LES/LDS de registro, 0F 00 en modo real, UD2 del juego | el juego se paraba | excepción 6, como un PC |
| MOV EAX,DR7 | 0 | 400h, como un PC |
| FILD/FISTP de 64 bits (copiar de 8 en 8 bytes) | perdía los bits bajos por encima de 2^53 | exacto |
| FNSAVE, FRSTOR, FNSTENV, FLDENV | no hacían nada | hechos, en 16 y 32 bits |
| FUCOMPP, FYL2X, FYL2XP1, FXTRACT, FPREM1, FBLD, FBSTP | faltaban | hechos |
| FPREM: bits del cociente | C1 y C3 cruzados | como el 387 |
| Avisos de división por cero, pila vacía o llena, y su resumen | faltaban | como el 387 |

Distintas a propósito: el prefijo 66h repetido (DOSBox-X lo anula de dos en dos; quitarlo
costaría tiempo en cada 66h), `FE F8` (el código propio con que DOSBox-X llama a su BIOS), y
leer o escribir un registro del coprocesador vacío o lleno (nosotros avisamos, como dice el
manual; DOSBox-X no). Los registros siguen siendo de 64 bits y no de 80.

## Modo protegido (2026-12-29, rama `video-sin-borrar`)

`--only cpu32,seg32,seg16`: las 710 formas de instrucción otra vez en un segmento de 32 bits,
y 484 casos de descriptores en uno de 32 y en uno de 16: cargarlos en cada registro, LAR, LSL,
VERR y VERW, límites, saltos y llamadas lejanas, puertas, LLDT, LTR e interrupciones.
Los avisos se recogen por una IDT del propio programa.

| Qué | Antes | Ahora |
|---|---|---|
| Instrucción que no existe, en modo protegido | el juego se paraba | excepción 6 por su IDT |
| IRET con un selector que no vale | el juego se paraba | excepción 13 u 11, ESP como estaba |
| LLDT, LTR e INT n que fallan | el juego se paraba | la excepción, en la instrucción |
| LES, LDS, LSS, LFS y LGS con prefijo 66h que fallan | se repetían sin el prefijo | desde el prefijo |
| JMP, CALL y RETF lejanos con prefijo 66h que fallan | se repetían sin el prefijo | desde el prefijo |
| ARPL | faltaba | hecha |
| CALL por una puerta de llamada, en el mismo anillo | faltaba | hecha |

Distintas, y apuntadas una a una en `tests/compare/known.txt`:

- Los LÍMITES de los segmentos de datos no se comprueban: sería una comparación en cada acceso
  a memoria. Un programa que cuente con ese aviso no lo recibe. DOSBox-X sí los mira.
- Un 67h suelto delante de un LES que falla: se repite sin él.
- CR2 no se guarda, porque no hay paginación, y los bits altos de CR0 salen a cero.
- El código de error de LLDT y LTR (nosotros quitamos los dos bits bajos, como el manual), y
  ARPL en 32 bits (el manual escribe 16 bits; DOSBox-X, 32).

Falta: puertas de llamada a un anillo interior, cambio de tarea, V86 y paginación.

## Vídeo, dos diferencias menos (2026-12-29)

- El modo 13h puesto SIN borrar encima del de 640x480 enseña lo que había, como un PC, y la
  función 0Fh contesta con el bit 7 cuando el modo se puso así.
- Los registros intermedios de la VGA conservan lo leído aunque se escriba después en el mismo
  sitio; antes se volvían a leer. Queda un caso: si esa escritura va por el camino rápido (modo
  0, máscara completa, sin operación), se pierde lo leído. Son 4 respuestas de `planar` y
  `modex`, en `known.txt`: mirarlo costaría una comparación en cada byte que pinta Wolf3D.

## El hardware (2026-12-29, rama `dosbox-tanda1`)

`scripts/dosbox_compare.py --only hard`: 175 preguntas directas a los circuitos (puertos e
interrupciones, sin pasar por la BIOS), en DOSBox-X y en DosAT 0.6.1. Medido en el emulador, no
leído del código. **Ayuda** (a cuántos juegos) es una estimación; los tamaños, también (*est.*).

| Pieza | Ya igual | Falta o contesta distinto | Ayuda | Coste (*est.*) |
|---|---|---|---|---|
| **Teclado, 8042** | teclas, A20 por 64h, 92h y D0h/D1h | ninguna orden recibe respuesta: LED (EDh), eco, identificar, velocidad (F3h), activar, reinicio, byte de órdenes (20h/60h), autopruebas (AAh, ABh). La respuesta a D0h no enciende el bit «hay dato» | algunos: quien espera el FAh sin límite se para | 400 B |
| **Sound Blaster** | versión, detección, bloques de 8 y 16 bits, seguidos y sueltos, ADPCM, pausa, entrada, interrupción pedida (F2h) | **80h, silencio con interrupción al final** (no llega nunca); 20h, F8h, 34h; el mezclador SB16 (30h-3Eh) arranca a 0 y no a F8h | algunos | 250 B |
| **FM** | OPL2 y sus relojes | DOSBox-X es OPL3 (388h lee 0; el nuestro, 6: OPL2). A propósito: el OPL3 dobla las voces y no hay procesador para ello | casi ninguno pierde el sonido, usan OPL2 | no se hace |
| **MPU-401, GUS, General MIDI** | «no hay» | DOSBox-X tiene MPU-401 | descartado: contestar que hay una haría elegir una música que no suena | no se hace |
| **PIC, interrupciones** | máscaras, EOI, en servicio, pedidas, vectores movidos (ICW2) | INT 71h no pasa a INT 0Ah; la segunda solo guarda la máscara, solo entrega la IRQ 8 | casi ninguno, salvo por el reloj | 60 B |
| **PIT, temporizador** | canales 0 y 2, modos, un solo disparo, lectura con cerrojo | orden de relectura (C0h-EFh) sin hacer: devuelve la cuenta en vez del estado; canal 1 parado; cuenta en decimal | algunos: medidores de velocidad y relojes de precisión | 200 B |
| **Reloj, CMOS** | hora, fecha, equipo | no guarda lo que se escribe; sin alarma, INT 1Ah AH=06h/07h; lo demás, hecho en la tanda 3 | algunos, pocos: reproductores de sonido digital y juegos que marcan el paso con ella | 500 B, nada si no se usa |
| **VGA, registros** | modos, planos, modos de escritura, paleta, partida, desplazamiento, 13h modificado, 480 líneas | el bloqueo de los registros 0-7 del CRTC (bit 7 del 11h) se ignora; 3CAh; líneas contadas por el retrazo horizontal (depende de la velocidad) | algunos | 60 B |
| **VGA, lo que se ve** | -- | **no se compara**: solo se comparan memoria y respuestas. Modos retocados a mano, 9 puntos, desplazamiento por píxel | muchos | primero, la herramienta |
| **VESA** | «no hay» | todo | algunos, casi todos de 1994 en adelante; el panel es de 320x240 | grande, ver `docs/17` |
| **Joystick** | «no hay mando», que es lo que hace DOSBox-X sin mando | mando de verdad con la cruceta | algunos, y a pocos les hace falta: casi todos admiten teclado | 300 B; el puerto más leído de Wolf3D no puede costar más |
| **Ratón** | el controlador (INT 33h) | por la BIOS (PS/2, INT 15h C2h) y por el puerto serie | casi ninguno | no se hace |
| **DMA** | los canales, cuenta y páginas | pedir por programa y el canal 0 | casi ninguno | no se hace |
| **Impresora y serie** | «no hay» en los puertos | INT 14h y 17h devuelven el registro como estaba: hay que contestar «sin respuesta» | casi ninguno | 40 B |
| **Disco por INT 13h** | parámetros | leer un sector devuelve AH=02h sin aviso de error y sin datos | casi ninguno; una protección podría creérselo | 40 B |
| **EMS y XMS** | 23 de 25 y 22 de 22 | VCPI (DEh) | ver paginación | -- |
| **Memoria superior (UMB)** | por XMS (10h, 11h) y, desde 2026-12-30, por DOS (5803h, módulo `UMB`) | -- | algunos: más memoria libre para quien pide 600 KB | sale de la del juego, solo si la pide |
| **MSCDEX** | entrar, leer, tamaños, datos | música del CD (órdenes de tocar y dónde va), contada como disco de una sola pista | algunos juegos de CD con música en pistas; las carpetas no la traen | sin archivos de música no hay qué tocar |
| **SHARE** (ANSI.SYS, hecho) | -- | DOSBox-X dice que está | casi ninguno; SHARE la piden algunos programas de Windows y de red | 20 B |
| **DPMI** | «no hay» | todo; DOSBox-X tampoco lo trae: lo pone el extensor del juego | casi ninguno | CWSDPMI de prueba |
| **Paginación, V86, cambio de tarea** | V86 parcial | paginación, puertas a otro anillo, tareas | pocos: ninguno de los que tenemos la enciende | grande, ver `docs/17` |

Igual a propósito y en `known.txt`: 125 casos del procesador, y lo mirado de texto, píxeles,
paleta, ratón, DOS y sonido.

**Los dos Aces** (pantalla negra tras el logotipo): registrados con `dosbox_trace.py`, hacen en
DosAT las mismas llamadas a DOS y BIOS que en DOSBox-X y con las mismas respuestas hasta donde
llega cada prueba (838 y 923 llamadas; las dos últimas son lecturas del mismo archivo, y a partir
de ahí DOSBox-X solo va más adelante). Así que **no les falta una función de DOS ni de BIOS**: queda
el vídeo o la EMS, que esa herramienta no registra. Se miran después de las tandas.

## La lista, en orden

Primero lo que ayuda a más y cuesta menos. Cada tanda es una versión: rama, comparación con
DOSBox-X sin diferencias nuevas, pruebas, juegos en el emulador y velocidad en la consola.

**Tanda 1, pequeña y segura** (hecha el 2026-12-29, sin una sola página menos para el juego):

- Teclado 8042: contesta a las órdenes por 60h y 64h. Una respuesta que nadie lee llama a la IRQ 1.
- Sound Blaster: silencio con su interrupción (80h), un byte MIDI (38h) que ya no se toma por
  otra orden, una muestra de entrada (20h), y el mezclador con sus valores desde el principio.
- Temporizador: relectura de cuenta y estado (C0h-FFh) y canal 1.
- VGA: el bloqueo de los registros 0-7 del CRTC, y 3CAh.

De 75 diferencias a 55. Se quedan fuera, a propósito: INT 13h (hoy leer un sector dice «bien»;
contestar «error» podría parar una copia que hoy arranca), INT 14h y 17h, la cuenta en decimal
y F8h. La CMOS que guarda y la alarma se miraron en la tanda 3.
La autoprueba del controlador contesta 55h, como el 8042; DOSBox-X dice AAh.

**Tanda 2, ver lo que se ve.** Una comparación de la IMAGEN: el mismo programa pinta en los dos y
se comparan los píxeles, por modos y con los registros retocados. Es herramienta, no núcleo. Es lo
que falta para cazar fallos de vídeo sin esperar a un juego. Después, arreglar lo que salga.
Hecho el 2026-12-29 (`scripts/dosbox_picture.py`, 46 escenas): de 17 iguales a 40. Arreglado:

- Los 256 colores que deja la BIOS. En 13h, un programa que no cargara su paleta salía en grises.
  Se ponen en cada cambio a 13h, salvo que el programa pida conservar la suya (AX=1201h, BL=31h).
- La paleta de texto y de 12h. Los colores 6 y 8 a 15 salen de las entradas 14h y 38h-3Fh, como en
  una VGA: son las que escribe el `SetRGBPalette` de Borland. Antes se leían las 0 a 15.
- El texto normal no miraba la paleta: un fundido o unos colores propios no se veían.
- Los modos de CGA tampoco: ahora sus cuatro colores pasan por los registros de atributos y la
  paleta, y siguen atendiendo a los puertos 3D8h y 3D9h, que una VGA no tiene.
- El bit de brillo de INT 10h AH=0Bh, BH=0, en los modos de CGA.
- Los fondos brillantes del texto (AX=1003h, BL=0).
- 160x100 en 16 colores, el truco de la CGA con filas de texto de dos o cuatro líneas.
- La máscara de la paleta (puerto 3C6h) en 256 colores, y los planos apagados (atributo 12h).

Lo que sigue distinto, y por qué se queda:

| Escena | Por qué |
|---|---|
| 13h con filas de cuatro líneas | nadie lo ha pedido; cuesta tocar el pintado de cada cuadro |
| 13h con la pantalla apagada (secuenciador 1, bit 5) | se ve el dibujo a medias en vez de negro |
| Texto de 50 filas | se ven 25: con 50 no se leerían las letras en el panel |
| 05h | paleta de una CGA de verdad (cian, rojo, blanco), a propósito |
| 06h, 360x240 | el panel tiene la mitad de puntos: no es un fallo |

**Tanda 3, relojes** (hecha el 2026-12-29, y con la consola quedan 64 B libres). El reloj de la placa
(puertos 70h y 71h) interrumpe: a la frecuencia que pida el registro A, o cada segundo, por la IRQ 8
(vector 70h). Los registros A y B guardan lo escrito, C dice qué ha pasado y se borra al leerlo, y el
bit de «actualizando» sube tras cada segundo: un programa que lo esperase se quedaba colgado. INT 15h
AH=83h avisa pasado un tiempo. El bucle solo se trocea más mientras un programa lo usa
(`x86_rtc_on`); para los demás no cambia nada. La grabación por la Sound Blaster (24h) da silencio
y su interrupción, en vez de dejar esperando al programa.

El sitio salió de quitar lo que quedaba del disco en un archivo: la ventana de sector de FatFs (512 B)
y el arranque y los contadores de la caché de sectores.

Se quedan fuera: la memoria del reloj no guarda lo escrito y no hay alarma (INT 1Ah AH=06h y 07h),
porque son de utilidades y costarían unos 170 B; y la IRQ 9, que ninguna de nuestras tarjetas usa.

**La consola de DOS** (2026-12-29, junto a la tanda 3). Lo que un programa escribe por DOS con
órdenes `ESC [` (colores, cursor, borrar, dónde está el cursor) se cumple, como en DOSBox-X, que lo
hace siempre; antes salían las órdenes escritas en la pantalla. INT 2Fh AX=1A00h dice que ANSI.SYS
está. Un tabulador avanza hasta la siguiente columna múltiplo de ocho; antes pintaba un símbolo.
Las órdenes las cumple el módulo `ANSI`; el núcleo solo las junta (`x86_con_put`). Se comprueba con
`dosbox_compare.py --only console`. De paso: al subir la pantalla, la línea nueva lleva el color que
había bajo el cursor (INT 10h AH=0Eh y DOS); antes salía siempre negra sobre un fondo de color. No se hacen: cambiar teclas (`p`), meter y quitar líneas
(`L`, `M`) y cambiar de modo (`h`, `l`).

**Tanda 4, memoria** (2026-12-30). La memoria superior por DOS: `AX=5803h` la enlaza y la suelta, y
`AH=48h` hace caso de los bits 6 y 7 de la estrategia (arriba y luego abajo, o solo arriba). Son 64 KB
en `D000h`, los mismos que ya daba XMS `AH=10h`; no existen hasta que alguien los pide, así que a los
demás no les cuesta nada. Lo que XMS ya repartió no se enlaza. Se comprueba con `dosbox_compare.py
--only memory` (grupo `umb`). Dos diferencias a propósito: sin enlazar, DOSBox-X reparte memoria
superior si la estrategia lo dice y nosotros no, como el DOS de verdad; y `BX=2` nos da error.

El hueco de los módulos no crece: `UMB` ocupa el sitio de `FCB`, como `ANSI` el de `VBIOS`
(`OVER`, en `mod_pack.py`), y el que llega echa al otro. Es el camino para los siguientes: un hueco
mayor quitaría dos páginas más al juego que cargue un módulo, y compartir sitio no quita ninguna.
No se mueve a módulo más código de las tandas 1 y 3: lo que queda en el núcleo lo llaman los
extensores (`AH=52h`, `33h`, `34h`: DOS/4GW, o sea Doom, Heretic y Dark Forces), y cargar un módulo
les costaría dos páginas durante toda la partida.

**Tanda 5, joystick** (2026-12-31, `[gamepad] joystick = on`, apagado de fábrica). La cruceta es la
palanca A y B y A sus botones: puerto 201h, donde cada eje dura un número de lecturas (8, 128 o 248) y no un tiempo, como `timed = false`
en DOSBox: por tiempo, el sonido que se hace en medio de un pulso le quita vueltas al juego, que lee
«arriba e izquierda» (2027-01-01: en Wolfenstein el jugador andaba solo; así no),
INT 15h `84h` y el bit 12 de la lista de equipo. Sin él todo contesta como antes: no hay joystick.
Los nombres de las teclas y su lector pasan a la memoria que se devuelve al juego al arrancar, y
con eso el núcleo ocupa 430 B menos que antes. `SYS15` comparte sitio con `FCB`, y `MUX` tiene el suyo.

**Consultar antes, por grandes:** paginación con VCPI (rama `paginacion`), música de CD, VESA.

**No se hace:** OPL3, MPU-401, GUS, ESS, ratón PS/2, PCI, APM, PC-98, PCjr, red, FCB raras.

Cómo se comprueba cada pieza:

| Pieza | Herramienta |
|---|---|
| Procesador, coprocesador, modo protegido | `dosbox_compare.py --only cpu,fpu,cpu32,seg32,seg16` |
| DOS, EMS, XMS, programas | `--only dos,memory,program` |
| Teclado, reloj, PIT, PIC, Sound Blaster, puertos | `--only hard,chips,sound,keyboard` |
| Memoria y registros de vídeo | `--only video,planar,modex,text,pixels,palette` |
| Imagen | `dosbox_picture.py` |
| Un juego entero, llamada a llamada | `dosbox_trace.py` |
| Paginación | `dosbox_paging.py` (rama `paginacion`) |
| Funciones que existen o no | `dosbox_coverage.py` |
