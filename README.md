# Explorer3DS

Aplicación homebrew para **Nintendo 3DS / 2DS / New 3DS** que mantiene todas
las funciones de **Recibe3DS** y añade un **explorador de archivos de la SD**
en la página web.

La 3DS muestra su IP en pantalla. En el PC se abre esa dirección en un
navegador y aparecen dos herramientas:

1. **Enviar archivo a la 3DS** (como Recibe3DS): arrastrar archivos,
   pulsar *Enviar* y ver progreso, velocidad y CRC.
2. **Explorador de archivos de la SD**: navegar por carpetas, crear,
   renombrar, copiar, cortar/mover, pegar, borrar, descargar y **comprimir o
   extraer ZIP** en la propia consola.

No hay que instalar nada en el PC.

## Características heredadas de Recibe3DS

- Servidor HTTP integrado en la 3DS (puerto `8080`).
- Subida con **una sola conexión HTTP**, en cola, uno detrás de otro.
- **CRC-32** calculado en el navegador y verificado en la 3DS; si falla, se
  borra el archivo parcial.
- Escritura en SD en un **hilo secundario con cola circular de 8 bloques de
  64 KB**, con `FSFILE_SetSize()` y `FS_WRITE_FLUSH`.
- El destino se elige en la consola con el pad **solo hasta que se abre el
  explorador web**; desde entonces manda la carpeta abierta en el navegador.
- Los archivos se escriben directamente en la SD y se les añade `_1`, `_2`,
  etc. si ya existen.
- Progreso, velocidad, porcentaje y contador de segundos en consola y en web.
- Funciona en Old 3DS / 2DS (`console`, sin GPU ni librerías extra).

## Novedades: explorador web

- Listado de cualquier carpeta de la SD con nombre, tipo y tamaño
  (`GET /api/list`).
- Navegación por ruta escrita, botón *↑ Subir*, *Raíz* y clic en carpetas.
- **Nueva carpeta**, **Renombrar**, **Borrar** (con confirmación).
- **Copiar / Cortar / Pegar** con un portapapeles en el navegador;
  se pueden seleccionar varios elementos con casillas.
- **Descargar** archivos al PC en streaming; una carpeta se baja como ZIP
  temporal (`GET /api/download`).
- **Comprimir ZIP** (selección de archivos/carpetas) y **extraer ZIP** dentro
  de la carpeta abierta, todo en la 3DS (`POST /api/zip`).
- **La carpeta abierta en el explorador es el destino de las subidas**
  (`GET/POST /api/dest` y cabecera `X-Upload-Path` en `/upload`).
- Todas las operaciones devuelven JSON y muestran el resultado en la web y
  en un aviso en la pantalla baja de la 3DS.

## Requisitos

- 3DS/2DS con homebrew (HBMenu / Luma3DS) y WiFi conectado a la red local.
- PC y 3DS en la **misma red**, en banda de **2,4 GHz**
  (la 3DS no soporta 5 GHz ni WPA3).
- Para compilar: **devkitARM + libctru + portlibs de 3DS** (`3ds-zlib`,
  que incluye `zlib` y `minizip`) de devkitPro.

Instalación de devkitPro (resumen):

```bash
wget https://apt.devkitpro.org/install-devkitpro-pacman
chmod +x install-devkitpro-pacman
sudo ./install-devkitpro-pacman
sudo dkp-pacman -S 3ds-dev 3ds-zlib
export DEVKITPRO=/opt/devkitpro
export DEVKITARM=/opt/devkitpro/devkitARM
```

En Windows se usa el instalador de devkitPro y se compila desde MSYS2.

## Compilación

```bash
cd explorer3ds
make
```

Genera `Explorer3DS.3dsx` y `Explorer3DS.smdh`. El Makefile funciona aunque
la ruta del proyecto contenga espacios.

Si editas `romfs/index.html`, regenera la copia embebida antes de compilar:

```bash
python tools/gen_index.py
make
```

También se puede compilar con Docker, sin instalar nada en el sistema:

```bash
docker run --rm --user "$(id -u):$(id -g)" \
  -v "$PWD:/work" -w /work devkitpro/devkitarm make
```

En Windows, `build.ps1` prueba Docker y, si no está, una distro WSL llamada
`devkitpro`; deja los binarios en `out\`. También está `Dockerfile` para
`docker build -t explorer3ds .`.

## Instalación en la SD

Copia ambos archivos a una carpeta de tu tarjeta SD:

```
SD:/3ds/Explorer3DS/Explorer3DS.3dsx
SD:/3ds/Explorer3DS/Explorer3DS.smdh
```

Arranca **HBMenu** desde la 3DS y abre **Explorer3DS**.

## Uso en la 3DS

La pantalla alta muestra la IP y la URL, y el destino de las subidas.

Pantalla baja: solo muestra el destino, el aviso temporal, el **Historial** y
`START: salir`. No hay navegación ni botones de operación en la consola: todo
se hace desde el navegador.

| Botón | Acción |
|---|---|
| B | Cancelar la operación en curso (barra de progreso activa) |
| START | Salir (durante una subida además cancela y borra el parcial) |

Mientras hay una barra activa, esa pantalla se mantiene fija: el bucle
principal deja de redibujar la pantalla normal y la barra repinta **las dos**
páginas del doble buffer, así que no parpadea durante una descarga larga. Al
cancelar se limpian los archivos parciales (ZIP temporal, copias a medias) y se
devuelven los elementos ya movidos; se vuelve a la pantalla anterior.

La carpeta abierta en el explorador web es siempre el destino de las subidas;
la consola solo la muestra. Por defecto se usa `/3ds/Recibe` (se crea sola).

## Uso en el navegador

Abre `http://IP:8080/` (con `http://` completo; en Firefox evita el
*HTTPS-First* escribiendo la URL entera).

**Sobre el aviso "no seguro" al descargar:** es normal. El servidor corre en la
3DS por **HTTP** (no HTTPS) y el navegador no puede verificar la identidad del
equipo ni cifrar la transferencia. Las cabeceras de descarga
(`application/octet-stream`, `Content-Disposition`, `nosniff`) ya están
puestas; el aviso viene por el esquema `http://`, no por el archivo. Puedes
pulsar **⋮ / Más opciones → Conservar / Continuar de todos modos** para guardar
los archivos que tú mismo has generado. No hay forma de que el navegador los
marque como "seguros" sin pasar a **HTTPS con un certificado de confianza**
(lo cual contradice el diseño HTTP de esta app) o sin añadir una excepción
manual en el navegador.

### Enviar archivos

Igual que Recibe3DS: arrastrar archivos, esperar a que se calcule el CRC,
pulsar **Enviar**. Al terminar aparece `CRC correcto`. Se guardan en la carpeta
que esté abierta en el explorador; la otra tarjeta de la página lo indica.

### Explorador

1. Escribe una ruta (por ejemplo `/3ds`) y pulsa **Ir**, o navega haciendo
   clic en los nombres de las carpetas.
2. Esa carpeta es ahora el destino de las subidas (la consola lo muestra).
3. Marca las casillas de los elementos que quieras operar.
4. Usa los botones:
   - **Copiar** o **Cortar** → guarda la selección en el portapapeles.
   - Entra en la carpeta destino y pulsa **Pegar**.
   - **Renombrar** (un elemento) → escribe el nuevo nombre.
   - **Borrar** → pide confirmación; borra carpetas de forma recursiva.
   - **Descargar** (un elemento) → baja el archivo con **su nombre original**
  (no aparece `Sin confirmar ...`). Si seleccionas una carpeta, la 3DS crea un
  ZIP temporal llamado `nombre.zip`, lo envía y lo borra; el navegador guarda
  `nombre.zip` leyendo el `Content-Disposition`. El navegador muestra el avance
  y el estado pasa a `Descargado nombre (tamaño)` al terminar; la 3DS también
  pinta la barra y lo añade al "Historial".
   - **Nueva carpeta** → la crea dentro de la carpeta actual.
   - **Comprimir ZIP** → crea el ZIP en la carpeta actual con la selección.
   - **Extraer ZIP** (un archivo `.zip`) → extrae aquí su contenido.
5. El resultado aparece justo debajo de la lista y en la pantalla baja.

### ZIP en la consola

- **Comprimir ZIP**: marca uno o varios archivos o carpetas, pulsa el botón y
  escribe el nombre (por defecto aparece el nombre del primer elemento
  seleccionado con `.zip` añadido). Se crea en la carpeta abierta con deflate
  nivel 1 (rápido en la 3DS). Las carpetas se incluyen de forma recursiva. El
  ZIP se escribe primero como `.tmp` y solo se renombra al terminar
  correctamente.
- La compresión y la extracción se ejecutan en un hilo con 192 KB de pila:
  `zipOpen3()` de minizip reserva 64 KB y con la pila del 3dsx se producía un
  data abort al comprimir.
- **Extraer ZIP**: selecciona un `.zip`, pulsa el botón y confirma. Se extrae
  en la carpeta abierta, se crean las subcarpetas necesarias y **nunca se
  sobrescribe** nada: si existe el destino se añade `_1`, `_2`, ... La
  extracción pide a minizip solo los bytes comprimidos (modo raw) y los infla
  con zlib, sin usar su lectura normal ni su comprobación de CRC, que marcaba
  como dañados ZIPs válidos. El CRC se verifica con el mismo algoritmo de las
  subidas. Si hay un problema de verdad, el aviso dice el archivo exacto y el
  motivo (CRC, error de zlib con código, escritura en la SD, cancelación...).
- Se rechazan rutas absolutas, `..` y nombres con caracteres de Windows para
  evitar *zip-slip*. No se admiten ZIP cifrados con contraseña.
- Durante la operación aparece **una barra de progreso en el explorador y en
  la pantalla baja de la 3DS**. Al comprimir se cuenta por bytes leídos (no
  solo por archivos terminados), así que un único archivo grande también mueve
  la barra; al extraer se cuentan entradas y bytes. La respuesta HTTP va en
  trozos, así que el navegador ve el avance mientras la consola trabaja.
- En la parte inferior de la pantalla baja hay un bloque permanente llamado
  **"Historial"**. Cada acción empieza por `#`, sigue con el nombre del
  archivo o carpeta afectado y luego `> acción`. Por ejemplo, al comprimir
  `archivo1.bin` aparece `#archivo1.bin> archivo1.zip`. Si el texto es largo
  ocupa más de una línea; los errores se pintan en rojo. Los cambios de
  destino **no** se registran (ya se ven como `Destino` arriba).
- Si algo falla, el mensaje indica el motivo real (indice dañado, carpeta no
  creada, límite superado, cifrado...) en vez de un genérico "cifrado o dañado".

## API HTTP

| Método y ruta | Descripción |
|---|---|
| `GET /` | Página principal |
| `GET /favicon.ico` | `204 No Content` |
| `POST /upload` | Subida de archivo (cabeceras `X-File-Name`, `X-File-CRC`, `X-Upload-Path`) |
| `GET /api/dest` | Devuelve la carpeta de subida actual |
| `POST /api/dest` | Fija el destino (`path=/3ds`) desde el explorador |
| `GET /api/list?path=%2F3ds` | Listado JSON (`n` nombre, `d` carpeta, `s` tamaño) |
| `GET /api/download?path=...` | Descarga en streaming (archivo o carpeta como ZIP temporal) con `Content-Disposition` |
| `POST /api/zip` | Comprimir / extraer ZIP; responde en trozos con el progreso |
| `POST /api/op` | Operaciones con cuerpo `application/x-www-form-urlencoded` |

Cuerpos de `/api/op`:

```
op=mkdir&path=/3ds&name=Carpeta
op=rename&src=/3ds/a&dst=/3ds&name=b
op=delete&src=/a&src=/b
op=copy&src=/a&src=/b&dst=/3ds/Recibe
op=move&src=/a&src=/b&dst=/3ds/Recibe
```

Cuerpos de `/api/zip` (mismo formato de formulario):

```
op=pack&src=/3ds/a.txt&src=/3ds/carpeta&dst=/3ds&name=copia.zip
op=unpack&src=/3ds/copia.zip&dst=/3ds
```

Respuesta: `{"ok":true,"message":"..."}` o
`{"ok":false,"message":"..."}` con estado HTTP 200/400.

## Límites y precauciones

- Solo funciona dentro de la LAN; el tráfico **no va cifrado** y la API no
  pide contraseña. Úsalo en una red de confianza.
- Las operaciones de la SD **no se pueden deshacer**: *Borrar* elimina también
  el contenido de carpetas; *Cortar* mueve el archivo.
- Copiar o mover archivos grandes bloquea temporalmente la interfaz de la
  consola mientras la SD trabaja.
- Un archivo individual no puede superar ~4 GB (límite de FAT32).
- No hay reanudación de subidas: si se corta la red, hay que volver a enviar.
- El puerto es fijo (`8080`). Cambia `PORT` en `source/main.c` si hace falta.
- La lista se limita a 400 entradas por carpeta y las copias a 12 niveles de
  profundidad para proteger la memoria de la consola. No se puede copiar,
  mover ni renombrar una carpeta dentro de sí misma.
- ZIP: máximo 2000 elementos y 2 GB extraídos por operación, 12 niveles de
  recursión al comprimir. La compresión usa deflate nivel 1; los ZIP con
  contraseña o con formatos poco habituales pueden fallar. La extracción
  nunca sobrescribe y descarta rutas que intenten salir de la carpeta.

## Estructura

```
explorer3ds/
├── LOGICA.md          Arquitectura, protocolo y decisiones
├── Makefile           Compilación 3DSX + SMDH
├── icon.png           Icono de 48x48
├── romfs/index.html   Página editable (subida + explorador)
├── source/main.c      Red, HTTP, CRC, SD, hilos, UI y API del explorador
├── source/index_html.h Copia embebida, generada desde romfs
├── tools/gen_index.py Regenera la copia embebida
├── Dockerfile         Compilación con la imagen oficial devkitARM
├── build.ps1          Compilación en Windows (Docker o WSL)
├── out/               Binarios compilados (3DSX + SMDH)
└── releases/          Recibe3DS v1.0/v1.1 y Explorer3DS v1.2 compilado
```

Los binarios ya compilados están en `out\Explorer3DS.3dsx` y
`out\Explorer3DS.smdh`; cópialos a `SD:/3ds/Explorer3DS/`.

La última release empaquetada, con binario, SMDH, fuente y hashes, está en
`releases\v1.2_20261129\`. Es la opción recomendada si solo quieres copiar
la app a la SD sin compilar.

## Solución de problemas

- **Página en blanco:** usa `http://IP:8080/` completo. Recarga con Ctrl+F5.
- **"sin conexión" en pantalla:** configura el WiFi de la 3DS y espera unos
  segundos; la app lo reintenta cada 2 s.
- **Firefox no carga la página:** desactiva *HTTPS-Only Mode* o pon
  `browser.fixup.fallback-to-https = false` en `about:config`.
- **El explorador muestra un error al listar:** comprueba la ruta (debe
  empezar por `/`) y que la carpeta exista.
- **No se puede borrar/renombrar:** la SD puede estar llena o el archivo
  estar en uso; comprueba los permisos de la carpeta.
- **`CRC incorrecto`:** repite la subida; la 3DS borra el archivo parcial.
