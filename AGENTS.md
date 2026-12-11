# AGENTS.md - Guia para continuar Explorer3DS

Este archivo resume lo necesario para que otra persona o IA pueda retomar el
proyecto sin contexto previo. El codigo y la documentacion estan en espanol;
mantener ese estilo.

## Que es

`Explorer3DS` es una app homebrew para Nintendo 3DS (`.3dsx`) que:

- Arranca un servidor HTTP en la consola (puerto `8080`).
- Sirve un explorador web de la SD desde el navegador del PC.
- Permite subir archivos, navegar, copiar, mover, renombrar, borrar,
  descargar archivos/carpetas, comprimir ZIP y extraer ZIP.
- Muestra el progreso real en la pantalla inferior de la 3DS y en la web.
- Usa solo HTTP en LAN; no hay HTTPS ni certificados.

La app es una evolucion de `Recibe3DS`, pero con explorador y nombre
`Explorer3DS`.

## Estructura

```
explorer3ds/
├── source/main.c        # Toda la logica: red, HTTP, SD, ZIP, UI, API
├── source/index_html.h  # HTML embebido (generado)
├── romfs/index.html     # UI web fuente
├── tools/gen_index.py   # Regenera index_html.h desde romfs/index.html
├── Makefile             # Build 3DSX + SMDH
├── build.ps1            # Ayuda de build en Windows
├── Dockerfile           # Entorno de build alternativo
├── README.md            # Uso y limites para el usuario
├── LOGICA.md            # Arquitectura, API y decisiones tecnicas
├── releases/            # Versiones empaquetadas (incluye Explorer3DS v1.2)
└── icon.png
```

No se versionan `out/`, `prueba/` ni `dumperror/` (artefactos locales,
ZIP de prueba y crash dumps).

## Compilacion

Requisito: devkitPro con el toolchain de 3DS (`devkitARM`, `libctru`,
`3ds-zlib`/minizip). En Windows se uso WSL con la distro `devkitpro`.

Comando tipico:

```bash
cd /ruta/a/explorer3ds
make
```

Salida:

```
out/Explorer3DS.3dsx
out/Explorer3DS.smdh
```

En este equipo se compilaba con:

```bash
wsl -d devkitpro -- bash /mnt/c/Users/David/AppData/Local/Temp/opencode/build_explorer3ds.sh
```

Ese script es local/temporal; no forma parte del repo. El `Makefile` es la
fuente de verdad.

### Si se cambia la web

`source/index_html.h` esta embebido en el binario. Tras editar
`romfs/index.html`, regenerar:

```bash
python tools/gen_index.py
```

Luego compilar. El script incrusta el HTML como array C.

## API HTTP (resumen)

- `GET /` -> UI web.
- `GET /favicon.ico`
- `POST /upload` -> subida binaria con cabeceras:
  - `X-File-Name` (URL-encoded)
  - `X-File-CRC` (CRC-32 hex del archivo)
  - `X-Upload-Path` (directorio destino)
- `GET /api/list?path=...`
- `GET/POST /api/dest` -> cambiar directorio actual.
- `POST /api/op` -> `op=mkdir|rename|delete|copy|move`.
- `GET /api/download?path=...` -> archivo o carpeta (carpeta como ZIP temporal).
- `POST /api/zip` -> `op=pack|unpack`, responde por `Transfer-Encoding: chunked`
  con lineas JSON de progreso.

Detalles y decisiones en `LOGICA.md`.

## Puntos criticos ya resueltos

- La pila del hilo ZIP es de `192 KB` porque `zipOpen3()` de minizip reserva
  ~64 KB.
- Los buffers grandes de `handle_api_op_inner()` son `static` para evitar
  desbordar la pila.
- La extraccion ZIP **no usa la lectura normal de minizip**:
  - Lee EOCD/directorio central.
  - Obtiene bytes comprimidos con `unzOpenCurrentFile3(..., raw=1)`.
  - Infla con `inflateInit2(&strm, -MAX_WBITS)` hasta `Z_STREAM_END`.
  - Calcula CRC propio con `crc32_update()` y acepta CRC del directorio
    central, cabecera local o data descriptor.
  - El data descriptor se lee en `data_off + comp_size`.
- La subida valida CRC en la consola; si coincide, el archivo es correcto.
- La pantalla superior muestra `ENVIANDO...` mientras hay subida, para no
  ensenar el resultado anterior.

## Como probar

1. Copiar `out/Explorer3DS.3dsx` a `SD:/3ds/Explorer3DS/`.
2. Arrancar la app en la 3DS.
3. Abrir `http://<IP-de-la-3DS>:8080/` en el PC.
4. Probar subida, navegacion, descarga, ZIP y extraccion.
5. Para depurar, mirar la pantalla inferior y los avisos de la web.

## Estado actual y pendientes

- El ZIP `Chrono Trigger  [NDS] Espanol.zip` se analizo y es valido; en PC
  infla y el CRC coincide. En la 3DS se cambio la extraccion a minizip raw +
  zlib propio para evitar falsos CRC.
- Si vuelve a fallar la extraccion, el mensaje ahora incluye codigo y mensaje
  de zlib (`datos del ZIP danados (-3: ... @bytes)`). Ese dato es clave.
- No hay HTTPS por decision del usuario.
- No se debe sobreescribir al extraer: se usan nombres unicos `_1`, `_2`, etc.
- Los cambios de destino no se registran en el Historial.

## Reglas de estilo

- UI y mensajes en espanol, sin acentos raros en la consola.
- Mantener el codigo en C compacto y sin dependencias nuevas si no hacen falta.
- Antes de tocar la extraccion ZIP, probar con ZIPs:
  - normales,
  - con data descriptor (flag bit 3),
  - con nombres UTF-8,
  - con carpetas.
- Verificar que `source/index_html.h` coincide con `romfs/index.html` tras
  cambios web.
