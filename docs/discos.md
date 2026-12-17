# Preparar los juegos

*[Read in English](discos.en.md) · Vuelve al [README](../README.md)*

Cada juego va en la tarjeta como **una carpeta con sus archivos**, tal cual,
en `/dos/`, y **un `.dos`** con su nombre en `/roms/dos/`, que es lo que sale en
la lista de retro-go. La carpeta es el disco `C:` del juego: lo que guarda
(partidas, configuración) se escribe ahí, en archivos normales.

## Paso a paso

1. Copia la carpeta del juego, ya instalado (ver más abajo), a la tarjeta como
   `/dos/MONKEY/`. Lo que haya dentro será la raíz de `C:`.
2. Mira cómo se llama el programa que arranca el juego (`MONKEY.EXE`,
   `DUNE2.EXE`, `GAME.BAT`…).
3. Crea `/roms/dos/MONKEY.dos`, un archivo de texto con, como mínimo:

   ```ini
   [autoexec]
   MONKEY
   ```

   El resto de opciones (botones, velocidad, sonido) están en
   [Configurar un juego](../README.md#configurar-un-juego-cfg) y en
   [cfg.md](cfg.md). Si la carpeta ya trae un `AUTOEXEC.BAT` que arranca el
   juego, el `.dos` puede estar vacío.

El nombre del `.dos` manda: es el que sale en la lista de retro-go y el de la
carpeta que el juego ve como `C:`. `MONKEY.dos` arranca `/dos/MONKEY/`, y
`MONKEY ISLAND 2.dos` arranca `/dos/MONKEY ISLAND 2/` (con espacios vale). Si
la carpeta no existe, el núcleo la crea vacía.

**Cada juego solo ve su carpeta.** Para él, `C:\` es `/dos/MONKEY/` y no hay
nada por encima: no puede leer ni escribir en la carpeta de otro juego, ni en
el resto de la tarjeta. Lo mismo vale para lo que instala un instalador, que
siempre acaba dentro de esa carpeta.

## Nombres de archivo

Dentro de la carpeta, los archivos y subcarpetas han de tener **nombres de DOS
(8.3)**: hasta 8 letras, un punto y hasta 3 más (`MONKEY.EXE`, `000.LFL`,
`SAVEGAME`). Los juegos de la época ya vienen así. En una tarjeta exFAT los
nombres largos no tienen versión corta, y el juego no los vería.

## Qué programa arranca

Por orden:

1. El que diga el `.dos`, en `[autoexec]` (ver [cfg.md](cfg.md)). Si el juego
   está en una subcarpeta, pon antes `cd \CARPETA`.
2. El que diga el `AUTOEXEC.BAT` de la carpeta del juego. Se entienden `cd`,
   `md` y una línea con el programa; `CAT` busca `CAT.COM` y luego `CAT.EXE`.

## Casos especiales

**Juegos con instalador.** Muchos juegos venían comprimidos y había que
instalarlos. Se pueden instalar en el PC con [DOSBox](https://www.dosbox.com/)
y copiar la carpeta ya instalada, o **instalarlos en la consola**:

1. Copia cada disquete en una carpeta dentro de la del juego:
   `/dos/JUEGO/DISCOS/DISCO1/`, `/dos/JUEGO/DISCOS/DISCO2/`…
2. En el `.dos`:

   ```ini
   [autoexec]
   mount a DISCOS\DISCO1
   a:
   INSTALL
   ```

   El instalador ve el primer disquete en `A:` e instala en `C:`, la carpeta
   del juego.
3. Cuando pida otro disquete, pulsa la tecla verde **`A:`** del teclado en
   pantalla y elige `DISCO2`.
4. Al terminar, cambia el `[autoexec]` para que arranque el juego (por ejemplo
   `cd \JUEGO` y `JUEGO`). La carpeta `DISCOS` ya se puede borrar.

Desde un CD es igual, con la imagen montada (ver abajo), `d:` en lugar de `a:`
y sin `mount a`.

**Juegos de varios disquetes.** Instálalos, como arriba. Los que no tienen
instalador y piden otro disquete durante la partida: o copias todos los
disquetes en la misma carpeta (casi todos lo buscan en el mismo sitio), o los
pones en carpetas `DISCOS\DISCO1`… con `mount a` y los cambias con la tecla
**`A:`**.

**Juegos de CD.** Dos formas:

- Copia a la carpeta del juego todo lo que use del CD. Valen los juegos que
  pueden leerlo todo desde el disco duro (por ejemplo las versiones «talkie»
  de Monkey Island 2 o de Indiana Jones and the Fate of Atlantis).
- O mete la imagen del CD (`.iso`, o `.cue` + `.bin`) en la carpeta del juego
  y móntala desde el `.dos`, con la línea de DOSBox tal cual:

  ```ini
  [autoexec]
  imgmount d C:\CD\JUEGO.iso -t iso
  JUEGO
  ```

  o con `[cd]` e `image = CD/JUEGO.iso`. El juego ve una unidad `D:`. Así
  todo lo del juego queda en su carpeta. No hay música de CD.

**Juegos de LucasArts en disquetes.** `scripts/lucasarts_unpack.py` saca los
archivos de los disquetes de instalación sin tener que instalar (ver
[TOOLING.md](../TOOLING.md)).

## Juegos que ya tienes en `.dsk`

Hasta la versión 0.2.2 cada juego era una imagen de disco `.dsk`. Para pasarlo
a carpeta, en el PC (hace falta **Python 3** y **mtools**: `sudo apt install
mtools` en Debian/Ubuntu, `brew install mtools` en macOS, WSL en Windows):

```
python3 scripts/dsk2dir.py SD MONKEY.dsk --cfg-dir CARPETA_DE_LOS_CFG
```

Deja `SD/dos/MONKEY/` y `SD/roms/dos/MONKEY.dos` (con el `MONKEY.cfg` dentro,
si está en `CARPETA_DE_LOS_CFG`): se copia `SD` en la raíz de la tarjeta. Con
varios `.dsk` a la vez, ponlos todos detrás de `SD`.

Sin mtools, cualquier programa que abra imágenes de disquete o de disco duro
(7-Zip, por ejemplo) sirve para sacar los archivos a mano. El `.cfg`,
renombrado a `.dos`, va a `/roms/dos/`.
