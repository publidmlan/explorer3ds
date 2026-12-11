# Lógica de Explorer3DS

Explorer3DS es Recibe3DS v1.1 con un explorador de la SD en la página web.
Este documento describe **la lógica y las decisiones**, para poder recrear el
proyecto o modificarlo sin repetir pruebas ya resueltas.

---

## 0. Reglas innegociables

1. **La consola siempre es el servidor.** El PC es solo un navegador.
2. **Una sola conexión HTTP por archivo subido.** Se probaron 3 y 6 `POST`
   paralelos y la 3DS no los gestiona de forma fiable.
3. **Streaming a la tarjeta SD:** el archivo nunca se carga entero en RAM.
4. **CRC-32 calculado en el navegador y verificado en la consola.** Si no
   coincide, o se cancela, se borra el parcial.
5. **HTTP llano sobre TCP/IPv4**, sin HTTPS.
6. **Interfaz en español** y primera línea de la pantalla alta terminada en
   `por dmlan`.
7. **No cambiar los parámetros de red/SD sin medirlos** (ver §8).
8. **Toda ruta que entra desde la web se normaliza** antes de tocar la SD:
   absoluta, sin `//`, sin `.` ni `..`, sin caracteres prohibidos por FAT32.

---

## 1. Contrato

### Entrada

- Usuario de la consola: solo observa. No hay navegación ni botones de
  operación en la pantalla baja; únicamente `START` para salir.
- Usuario del PC: abre `http://<IP>:8080/`.
  - Pestaña/enviar: arrastra archivos y pulsa *Enviar*.
  - Explorador: navega por la SD, ejecuta operaciones y decide el destino.

### Salida

- Archivos escritos en la carpeta abierta en el explorador web, con nombres
  únicos.
- Operaciones de SD realizadas por la API, con aviso en pantalla baja.
- Bloque **"Historial"** al final de la pantalla baja: un historial circular
  de 4 entradas alimentado por `set_notice()` / `set_error_notice()`. Cada
  entrada tiene el formato `#nombre> accion` (ASCII, para evitar problemas de
  codificación en la fuente de la consola) y se imprime con `print_wrapped()`,
  que la parte en varias líneas si hace falta. Permanece después de que expire
  el aviso temporal (`NOTICE_MS`). Los cambios de destino no se registran:
  `POST /api/dest` solo responde JSON, porque el destino ya aparece como
  `Destino` en la pantalla superior.
- Progreso, velocidad, porcentaje y segundos en consola y en web.

### Controles de la consola

| Botón | Fuera de transferencia | Durante transferencia |
|---|---|---|
| B | — | Cancela la operación con barra y vuelve a la pantalla anterior |
| START | Salir | Cancela, borra el parcial y sale (`g_quit`) |

`op_begin()` / `op_end()` delimitan la operación y ponen `g_operation`. Mientras
es `true`, el bucle principal **no** dibuja ni hace `present_frame()`: la propia
operación es dueña de la pantalla y hace sus propios swaps. Además,
`draw_operation_progress()` y `draw_transfer()` repintan la pantalla superior
antes de cada swap, de modo que las dos páginas del doble buffer quedan iguales
y una descarga larga ya no alterna entre la pantalla de progreso y la normal.
Los `present_frame()` que había justo después de esas funciones se han quitado:
un segundo swap sin repintar volvía a sacar la imagen anterior.

`op_cancelled()` lee `KEY_B` con `hidScanInput()` desde cada bucle de trabajo
(incluido el hilo ZIP, porque el principal está bloqueado en `threadJoin()`) y
fija `g_cancel`. Al cancelar:

- ZIP: se borra el `.tmp` de compresión; al extraer se borra el archivo en
  curso antes de `unzCloseCurrentFile()`.
- Copia: `copy_path()` / `copy_file_simple()` borran el destino parcial.
- Movimiento: se guardan las parejas origen/destino y se deshacen en orden
  inverso.
- Descarga: se corta el envío, se cierra el archivo local y se escribe
  `#nombre> cancelado` en el historial.
- Subida: se borra el parcial como con START (pero sin salir de la app).

El resto de botones y todo el código del explorador local (`Browser`,
`browser_open()`, `browser_go_up()`, `browser_input()`, `browser_visible()`)
se han eliminado. La pantalla baja solo pinta el destino, el aviso, el
`Historial` y `START: salir`; la línea `Explorando:` y el listado `Carpetas:`
ya no existen. El destino lo fija siempre la web (`POST /api/dest` o la
cabecera `X-Upload-Path` de `/upload`).

---

## 2. Arquitectura

```
                MISMA LAN (WiFi 2,4 GHz)
 ┌────────────────┐                    ┌──────────────────────────┐
 │ Navegador PC   │  GET /             │ 3DS (SERVIDOR)           │
 │ ----           │  POST /upload ───► │ main loop                │
 │ CRC en JS      │  GET/POST /api/dest│  ├─ server_poll()        │
 │ portapapeles   │  GET /api/list ──► │  ├─ handle_upload()      │
 │ JSON           │  POST /api/zip ───► │  │   └─ cola de 8×64 KB  │
 │ cwd = destino  │  POST /api/op ───► │  ├─ handle_api_zip()    │
 │                │  GET /api/download │  │                       │
 └────────────────┘                    │  └─ hilo escritor SD     │
                                       └──────────────────────────┘
```

Componentes:

- **Bucle principal (`main`)**: pad, WiFi, dibujo y `server_poll()`.
- **Red (`net_try_start`, `server_poll`)**: socket no bloqueante, cabeceras
  sin bloquear, 4 huecos de cliente, `CLIENT_HDR` = 16 KB.
- **HTTP (`handle_request`)**: rutas y validación.
- **Subida (`handle_upload`)**: CRC incremental, cola circular y respuesta.
- **API (`handle_api_get_dest`, `handle_api_set_dest`, `handle_api_list`,
  `handle_api_op`, `handle_api_zip`, `handle_api_download`)**: destino de
  subidas, listado JSON, operaciones SD, ZIP y descarga en streaming.
- **Explorador de consola (`browser_*`)**: solo carpetas, máximo 16.
- **UI (`draw_top`, `draw_browser`, `draw_transfer`, `draw_operation`)**.
- **Web (`romfs/index.html` + `source/index_html.h`)**.

---

## 3. Flujo de la subida (Recibe3DS con destino web)

1. Al arrancar: CRC, gráficos, doble buffer, RomFS, `acInit()`, `ndmuInit()`.
   Destino por defecto `/3ds/Recibe`.
2. `ACU_GetStatus()` se comprueba cada 2000 ms hasta que devuelve 3.
3. `memalign(0x1000, 0x200000)`, `socInit()`, `SOCU_GetIPInfo()` validada,
   `socket()`, `SO_REUSEADDR`, `SO_RCVBUF=65535` **antes de `bind()`**,
   `bind(0.0.0.0:8080)`, `listen(16)`, `O_NONBLOCK`.
4. La web calcula el CRC en trozos de 1 MB con `FileReader`.
5. `POST /upload` con `X-File-Name` (URL-encoded), `X-File-CRC` (8 hex),
   `X-Upload-Path` (URL-encoded, la carpeta abierta en el explorador),
   `Content-Length` y el archivo como cuerpo raw.
6. `handle_upload()` normaliza `X-Upload-Path`, comprueba que sea una carpeta
   existente y actualiza `st.dest`. Si la cabecera falta, usa `st.dest`
   (compatibilidad con clientes antiguos).
7. Se guardan los bytes del cuerpo que llegaron con las cabeceras (`body0`).
8. Se abre con `FSUSER_OpenFileDirectly()` sobre ruta UTF-16 y se reserva el
   tamaño con `FSFILE_SetSize()`.
9. Bucle de `recv(65536, MSG_DONTWAIT)` con `select(100 ms)` de respaldo,
   START comprobado en cada vuelta y CRC incremental.
10. La cola de 8 bloques alimenta al hilo escritor, que usa
    `FSFILE_Write(..., FS_WRITE_FLUSH)`.
11. Al terminar: `threadJoin`, `FSFILE_Close`, comparación de CRC y
    `remove(full)` si hubo error o cancelación.

---

## 4. Flujo del explorador

### 4.1 Destino de las subidas

`GET /api/dest` devuelve `{"ok":true,"path":"/3ds/Recibe"}`. La web lo usa al
cargar para abrir el explorador en la carpeta vigente.

Cada vez que `load(path)` termina (navegación, operación o arranque), la web
envía `POST /api/dest` con `path=<cwd>`. El servidor normaliza la ruta, exige
que exista y sea carpeta, y escribe `st.dest`. Además, cada `/upload` lleva
`X-Upload-Path` con el mismo valor para fijar el destino aunque se pierda
alguna señal. La consola no tiene explorador local: solo muestra `st.dest`.

### 4.2 Listado

`GET /api/list?path=%2F3ds`

1. `form_value()` lee `path` de la query; si falta, usa `/`.
2. `normalize_path()` produce una ruta segura.
3. `opendir()` + `readdir()` + `stat()`, máximo 400 entradas.
4. Orden: primero carpetas, luego archivos, por `strcmp` del nombre.
5. JSON compacto:

```json
{"ok":true,"path":"/3ds","items":[{"n":"Recibe","d":true,"s":0},
 {"n":"a.txt","d":false,"s":1234}],"truncated":false}
```

El búfer JSON es estático (48 KB) y se envía en trozos de 4 KB.

### 4.3 Operaciones

`POST /api/op` con `application/x-www-form-urlencoded`.
`server_poll()` espera a tener el cuerpo completo (según `Content-Length`)
antes de despachar la petición; `/upload` se excluye porque su cuerpo es
grande y lo consume `handle_upload()`.

| `op` | Parámetros | Acción |
|---|---|---|
| `mkdir` | `path`, `name` | `mkdir()` (crea antes los padres con `ensure_dir()`) |
| `rename` | `src`, `dst`, `name` | `rename_path(src, dst/name)`, falla si ya existe |
| `delete` | `src` repetido | `remove_path()` recursivo; `rmdir()` para carpetas |
| `copy` | `src` repetido, `dst` | `copy_path()` recursivo con nombres únicos |
| `move` | `src` repetido, `dst` | `rename_path()` a `dst/basename` con nombre único |

`rename_path()` prueba, en orden:

1. `rename()` de newlib.
2. `FSUSER_RenameFile()` / `FSUSER_RenameDirectory()` con rutas UTF-16.
3. Para archivos, `copy_file_simple()` + `remove()` como último recurso.

`copy_file_simple()` usa bloques de 32 KB y `fopen`/`fread`/`fwrite`.
Los nombres de destino se generan con `make_unique_path()` (`_1`, `_2`, ...),
la misma función que usa la subida. `path_is_inside()` rechaza copiar, mover o
renombrar una carpeta dentro de sí misma para evitar copias recursivas.

Todas las operaciones llaman a `draw_operation()` antes de bloquear la SD y
a `set_notice()` al terminar, para que la consola no parezca colgada.

### 4.4 Descarga

`GET /api/download?path=/3ds/a.txt`

1. Ruta normalizada; se rechaza `/`. Si `stat()` dice que es carpeta, se
   construye un ZIP temporal `.<nombre>.zip.tmp` en su carpeta padre con
   `zip_plan_tree()` + `zip_add_tree()`, se cierra y se renombra a
   `<nombre>.zip`. Se usa `ZipProgress` con `fd = -1` para pintar la barra en
   la consola sin mezclar líneas JSON en la respuesta binaria. Tras enviarlo,
   ese ZIP se borra: no queda basura en la SD. B cancela también esta fase.
2. Para archivo (o para el ZIP ya terminado): `stat()` para `Content-Length`,
   `fopen()` y `fread()` en bloques de 16 KB.
3. `Content-Type: application/octet-stream` y `Connection: close`.
4. `Content-Disposition: attachment; filename="..."; filename*=UTF-8''...`
   con el nombre base del archivo, o con `<carpeta>.zip` si era una carpeta.
   `header_plain_name()` escapa comillas y caracteres de control;
   `header_attr_name()` codifica los bytes UTF-8 originales según RFC 5987.
   Así el navegador no guarda `Sin confirmar <n>.dump`.
5. En la 3DS se pinta `Descargando <nombre>` con barra cada 200 ms y se
   registra el inicio y el final con `set_notice()` (historial de la pantalla
   baja). Para carpetas el historial usa el nombre de la carpeta, no el del
   ZIP temporal.
6. En la web se usa `fetch()` + `res.body.getReader()`: se acumulan los
   trozos, se actualiza el estado con bytes recibidos y, cuando el stream
   acaba, se crea un `Blob` y se pulsa un `<a download>`. El nombre definitivo
   se lee de `Content-Disposition` (`downloadName()`), por lo que una carpeta
   se guarda como `nombre.zip`. El estado final es
   `Descargado <nombre> (<tamaño>)`; ya no se queda en `Descargando...` aunque
   el navegador muestre un `.crdownload` temporal.

### 4.5 Portapapeles del navegador

El portapapeles vive **en el navegador**, no en la consola:

```js
clipboard = { mode: 'copy' | 'cut', items: ['/ruta/1', '/ruta/2'] }
```

*Copiar* y *Cortar* solo guardan rutas. *Pegar* envía `op=copy` u `op=move`
con esas rutas y `dst=cwd`. Tras un *Cortar* correcto se limpia el
portapapeles. La selección se guarda en un `Set` de rutas completas.

### 4.6 ZIP en la consola

`POST /api/zip` con `application/x-www-form-urlencoded`:

```
op=pack&src=/3ds/a.txt&src=/3ds/carpeta&dst=/3ds&name=copia.zip
op=unpack&src=/3ds/copia.zip&dst=/3ds
```

**Hilo de trabajo:** `handle_api_zip()` crea un hilo con
`ZIP_THREAD_STACK = 192 KB` y espera a que termine. El motivo es que
`zipOpen3()` de minizip reserva `0x10000 + 0x174` bytes de pila; con la pila
por defecto del 3dsx el primer `str` del prólogo caía justo por debajo del
límite y producía un *data abort* (`crash_dump_00000000.dmp`, `dfsr=0x805`,
`far = sp + 16`). El cuerpo de la petición vive en `ClientSlot.hdr`, así que
el servidor no sigue recibiendo clientes hasta que el hilo acaba.

El mismo tipo de fallo apareció después al renombrar
(`crash_dump_00000003.dmp`, `dfsr=0x805`, `far = sp + 4`): las tablas
`moved_from` / `moved_to` de `16 × MAX_PATH` añadidas para deshacer movimientos
elevaron el marco de `handle_api_op_inner()` a `0x6e00 + 0xdc` bytes (~28 KB).
`addr2line` situaba el `str r3, [sp, #4]` del prólogo justo en esa función.
Ahora `srcs`, `moved_from` y `moved_to` son `static` (el servidor es monohilo),
por lo que el marco baja a ~4 KB y `rename_path()` (otras 2 KB de UTF-16) cabe
sin problema.

**Compresión** (`zip_job_run`, rama `pack`):

1. Se normaliza `dst` (carpeta existente), los `src[]` y `name`
   (`sanitize_name()` + extensión `.zip` si falta; `make_unique_path()`).
2. Se escribe primero en `.<name>.<n>.tmp` dentro de `dst` para no dejar un
   ZIP a medias si falla; solo al terminar bien se llama a `rename_path()`.
3. `zipOpen()` + `zipOpenNewFileInZip()` / `zipWriteInFileInZip()` de
   **minizip**, con `Z_DEFLATED` y `ZIP_LEVEL=1` (nivel 9 tarda demasiado en
   una consola antigua). Los directorios se guardan como entradas con `/`
   final y se recorren con `zip_add_tree()` (tope de 12 niveles).
4. El propio `.tmp` se excluye al comprimir la carpeta que lo contiene.
5. Al terminar se cierra el ZIP, se renombra y se avisa del número de
   elementos incluidos.

**Extracción** (rama `unpack`):

1. Debe venir un solo `src` existente y no ser carpeta.
2. `unzOpen()` + `unzGoToFirstFile()` / `unzGoToNextFile()`.
3. Cada nombre se pasa por `zip_safe_relpath()`: se rechazan rutas absolutas,
   `..` (resueltas por `normalize_path()` sin salir de la raíz), barras
   invertidas y letras de unidad de Windows para evitar *zip-slip*.
   **Importante:** `normalize_path()` quita la barra final, así que
   `zip_safe_relpath()` la vuelve a añadir; si no, una entrada `carpeta/`
   se creaba como archivo y los archivos dentro fallaban con el error
   genérico "¿cifrado o dañado?".
4. Las entradas de carpeta se detectan por la barra final o por
   `info.external_fa` (atributo DOS de directorio o modo Unix `S_IFDIR`) y se
   crean con `ensure_dir()`. Los archivos se escriben en bloques de 16 KB con
   `fopen`/`fwrite` y nombre único (`make_unique_path()`): **nunca se
   sobrescribe** un archivo existente.
5. Topes: 2000 elementos y 2 GB de datos descomprimidos. Un error borra el
   parcial y devuelve `{"ok":false}` con el motivo concreto en `message`.

### Progreso en directo

`zip_job_run` responde con `Transfer-Encoding: chunked` en cuanto empieza
el trabajo. Cada línea es un JSON independiente:

```
{"pct":12,"label":"carpeta/archivo.txt"}
{"ok":true,"message":"Extraidos 12 archivo(s) en /3ds"}
```

`zip_report()` pinta la barra de 28 celdas en la pantalla baja con
`draw_operation_progress()` y envía la línea al navegador, con un mínimo de
80 ms entre envíos. `done` y `total` son `u64`:

- **Comprimir:** `zip_plan_tree()` suma los bytes de todos los archivos más
  una unidad por entrada (carpeta o cierre de archivo). `zip_add_tree()`
  llama a `zip_report()` dentro del bucle de `fread()`, con
  `base + bytes_leídos`, de modo que un solo archivo grande avanza por
  bytes y no salta de 0 % a 100 %.
- **Extraer:** se cuentan las entradas en una primera pasada y se usa el
  tamaño sin comprimir del directorio central para avanzar dentro de un
  archivo grande (100 pasos por entrada).

Al terminar se envía la línea final y `0\r\n\r\n`.

### 4.6.1 Extracción y verificación del CRC

`zip_extract_all()` lee el End Of Central Directory y recorre el directorio
central para saber nombre, tamaños, CRC y método de cada entrada. Los bytes
comprimidos se obtienen con `unzOpenCurrentFile3(..., raw=1)` y
`unzReadCurrentFile()`: minizip calcula la posición exacta de los datos a
partir de la cabecera local, mientras que la descompresión se hace aparte con
`inflateInit2(&strm, -MAX_WBITS)` hasta `Z_STREAM_END`, sin limitar la salida
al tamaño sin comprimir declarado.

El CRC se calcula con `crc32_update()` (la misma tabla que usan las subidas) y
se acepta si coincide con el CRC del directorio central, el de la cabecera
local o el del *data descriptor* (algunos ZIPs solo rellenan uno). El
descriptor se lee siempre en `data_off + comp_size`, independientemente de
cuántos bytes haya consumido zlib.

El motivo de no usar la lectura normal de minizip es que su versión antigua
limita la salida a `rest_read_uncompressed` y devuelve `UNZ_CRCERROR` en ZIPs
perfectamente válidos. En modo raw minizip solo entrega bytes comprimidos y
no comprueba nada; quien valida es nuestro CRC.

Si hay un problema de verdad, el aviso incluye el nombre de la entrada y el
motivo concreto:

- CRC distinto en todas las fuentes → `CRC incorrecto en <archivo>`;
- error de zlib → `datos del ZIP danados (<código>: <msg> @<bytes>)`;
- `fwrite`, `fclose`, la cancelación con B y el límite de 2 GB tienen mensajes
  propios, en vez del genérico «cifrado o dañado».

---

## 5. Constantes

| Constante | Valor | Razón |
|---|---|---|
| `PORT` | `8080` | Fijo |
| `SOC_BUFFERSIZE` | `0x200000` | 1 MB daba ventana de 32 KB; 4 MB fallaba |
| `SOC_ALIGN` | `0x1000` | Alineación SOCU |
| `LISTEN_RCVBUF` | `65535` | 65536 desborda el campo de 16 bits |
| `RECV_CHUNK` / `WRITE_CHUNK` | `65536` | Bloque medido óptimo |
| Cola de escritura | 8 × 64 KB | 3 buffers y 96/128 KB empeoraban |
| Hilo escritor | core 0, prioridad `0x20` | Medido |
| `MAX_BODY` | `4*1024^3 - 1` | Límite FAT32 |
| `CLIENT_HDR` | `16384` | Antes 8192; ahora caben varias rutas largas |
| `MAX_CLIENTS` | `4` | Más → `503` |
| `MAX_ENTRIES` | `16` | Carpetas visibles en consola |
| `ACTION_LOG_LINES` | `4` | Entradas del "Historial" (con wrap) |
| `MAX_PATH` / `MAX_NAME` | `512` / `256` | Rutas y nombres |
| `MAX_OP_SOURCES` | `16` | Máximo de elementos por operación |
| `MAX_LIST` / `LIST_BUF_SIZE` | `400` / 48 KB | Tope de listado web |
| `ZIP_LEVEL` | `1` | Deflate rápido; el nivel 9 bloquea la 3DS |
| `ZIP_BUF_SIZE` | 16 KB | Bloque de lectura/escritura del ZIP |
| `ZIP_THREAD_STACK` | 192 KB | `zipOpen3()` reserva 64 KB de pila |
| `MAX_ZIP_ENTRIES` / `MAX_ZIP_TOTAL` | `2000` / 2 GB | Topes al extraer |
| Profundidad de copia / ZIP | 12 | Evita recursiones desbocadas |
| Timeout de cabeceras | 5000 ms | Cierra clientes lentos |
| Reintento WiFi | 2000 ms | Espera a `ac` |

---

## 6. Errores y cancelación

- Cabecera incompleta en 5 s → cierra ese cliente.
- Más de 4 conexiones → `503`.
- Falta nombre/CRC o CRC inválido → `400` y borrado del parcial.
- B durante cualquier operación con barra → cancelación, limpieza del parcial
  y vuelta a la pantalla anterior (sin salir de la app).
- START durante la subida → cancelación, borrado del parcial y salida.
- Rutas web no válidas → `400` en JSON, sin tocar la SD.
- Operación parcialmente fallida → `{"ok":false,...}` con el detalle.
- ZIP sin nombre, ZIP de destino inexistente o más de un ZIP al extraer →
  `400` antes de iniciar el streaming; errores durante la operación → línea
  final `{"ok":false,...}` en el mismo stream. Se borra el parcial y el
  `.tmp` de la compresión.
- Los avisos de error se pintan en rojo en la pantalla baja, tanto en el
  aviso temporal como en su entrada correspondiente del "Historial".

---

## 7. Web

La página se edita en `romfs/index.html`. Después hay que ejecutar:

```bash
python tools/gen_index.py
```

para actualizar `source/index_html.h`. El divisor de 100 caracteres del
generador respeta las secuencias UTF-8 (los emojis del explorador partían un
`%C3` en la versión ingenua del script).

La web tiene dos bloques independientes:

- El bloque de subida conserva el CRC, la cola, la barra y la velocidad de
  Recibe3DS, y añade la cabecera `X-Upload-Path` con `explorerCwd`.
- El bloque del explorador usa `fetch()` contra `/api/*`, `URLSearchParams`
  para los formularios, `textContent` para los nombres (nunca `innerHTML`
  con datos de la SD) y `encodeURIComponent()` para las rutas. La variable
  compartida `explorerCwd` se actualiza en cada `load()` y la usa la subida.
- Los botones **Comprimir ZIP** y **Extraer ZIP** comparten `zipAction()`, que
  muestra `#zipProgress`, envía `/api/zip` con `postZip()` y recarga el
  listado. `postZip()` lee `res.body.getReader()`, separa las líneas JSON y
  llama a `zipBar()` con cada `pct`; al terminar oculta la barra. Comprimir pide el
  nombre con `prompt()` y propone `basename(primer_elemento) + '.zip'`;
  extraer pide confirmación porque crea varios archivos. Si el navegador no
  soporta streams, usa `res.text()` como alternativa.
- **Descargar** crea un `<a download>` cuyo nombre se toma de
  `Content-Disposition` (`downloadName()`, con `basename()` como reserva). Así
  se guarda el nombre original del archivo o `<carpeta>.zip` cuando se baja una
  carpeta.

---

## 8. Decisiones ya probadas (no repetir)

| Experimento | Resultado | Conclusión |
|---|---|---|
| Sin hilo escritor, 64 KB | 118 s | El hilo es clave |
| Con hilo, 128 KB | 94 s | Bloque grande frena la red |
| Con hilo, 32 KB | 102 s | La SD se dispara |
| 3 buffers de 64 KB | 92 s | Más buffers no ayudan |
| Escritor en core 1 | 135 s | Nunca usar core 1 |
| Sin `gspWaitForVBlank()` | 93 s | Mantener VBlank |
| 3 o 6 `POST` paralelos | `400`, velocidades falsas | Una sola conexión |
| `SO_RCVBUF` tras `accept()` | ventana no negociada | Antes de `bind()` |
| 1 MB de contexto SOCU | ventana 32 KB | 2 MB |
| 2,5 / 3 / 4 MB de contexto | fallos de conexión | 2 MB |
| Ventana 65536 | `ERR_EMPTY_RESPONSE` | 65535 |
| NDM + Home lock estilo 3hs | 78 s | Mantenerlo |
| Cola 8 + `SetSize` + `FS_WRITE_FLUSH` | 78 s, `SD 27 s` | Configuración actual |
| `#include <zip.h>` | `zip.h: No such file` | Usar `<minizip/zip.h>` (la extracción es propia) |
| `minizip` como paquete aparte | no existe | Viene dentro de `3ds-zlib` |

**Configuración ganadora:** cola de 8 × 64 KB, `FSFILE_SetSize()` +
`FSFILE_Write(..., FS_WRITE_FLUSH)`, NDM lock, Home lock, core 0, prioridad
`0x20`, ventana 65535, 2 MB SOCU y VBlank activo.

---

## 9. Archivos

| Archivo | Qué contiene |
|---|---|
| `source/main.c` | Red, HTTP, CRC, SD, ZIP, hilos, UI y API del explorador |
| `source/index_html.h` | Copia embebida, generada desde `romfs` |
| `romfs/index.html` | Subida + explorador web |
| `tools/gen_index.py` | Regenerador de la copia embebida |
| `Makefile` | Compilación 3DSX + SMDH; enlaza `-lminizip -lz` desde portlibs |
| `Dockerfile` / `build.ps1` | Compilación con Docker o WSL |
| `README.md` | Uso, compilación y límites |
| `out/` | Binarios compilados (3DSX + SMDH) |
| `releases/` | Copias históricas de Recibe3DS v1.0/v1.1 |
