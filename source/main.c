/*
 * Explorer3DS - recibe archivos y explora la SD desde un PC en la LAN.
 *
 * La 3DS abre un servidor HTTP muy pequeño. Desde el PC se abre
 * http://<IP-de-la-3DS>:8080/ y se tienen dos herramientas:
 *   - el receptor de archivos original (POST /upload, con CRC-32);
 *   - un explorador de la SD (listar, crear, renombrar, copiar,
 *     mover, borrar y descargar) mediante las rutas de la API.
 *
 * Compilado con devkitARM + libctru.
 */

#include <3ds.h>
#include <3ds/util/utf.h>

#include <stdio.h>
#include <stdlib.h>
#include <string.h>
#include <strings.h>
#include <stdarg.h>
#include <errno.h>
#include <fcntl.h>
#include <dirent.h>
#include <sys/stat.h>
#include <sys/socket.h>
#include <sys/select.h>
#include <sys/time.h>
#include <netinet/in.h>
#include <arpa/inet.h>
#include <unistd.h>
#include <malloc.h>

#include "index_html.h"

#include <minizip/zip.h>
#include <minizip/unzip.h>
#include <zlib.h>

#define PORT            8080
#define MAX_PATH        512
#define MAX_NAME        256
#define ACTION_LOG_LINES 4
#define MAX_CLIENTS     4
/* 16 KB: las peticiones del explorador pueden llevar varias rutas largas. */
#define CLIENT_HDR      16384
#define MAX_OP_SOURCES  16
#define MAX_LIST        400
#define LIST_BUF_SIZE   (48 * 1024)
/* ZIP: nivel 1 para que la 3DS no se quede colgada comprimiendo. */
#define ZIP_LEVEL       1
#define ZIP_BUF_SIZE    (16 * 1024)
#define MAX_ZIP_ENTRIES 2000
#define MAX_ZIP_TOTAL   (2ULL * 1024ULL * 1024ULL * 1024ULL)
#define SOC_ALIGN       0x1000
/* 2 MB es el valor estable: con 1 MB solo entraban 32 KB de ventana y con
   4 MB SOCU rechazaba la conexion al abrir la pagina. */
#define SOC_BUFFERSIZE  0x200000
/* SOCU:recvfrom usa un IPC_Desc_Buffer, admite bloques grandes. */
#define RECV_CHUNK      65536
/* Tamano del bloque que se escribe de una vez en la SD (valor estable).
   Con el hilo escritor, 64 KB dio mejor resultado que 96 o 128 KB. */
#define WRITE_CHUNK     65536
/* 65535 B es el maximo que acepta SOCU: 65536 desborda y rompe la conexion.
   Se aplica ANTES de listen(). */
#define LISTEN_RCVBUF   65535
#define MAX_BODY        (4ULL * 1024ULL * 1024ULL * 1024ULL - 1ULL)
#define NOTICE_MS       3500

static PrintConsole g_top, g_bottom;
static char g_ip[32] = "0.0.0.0";
/* START siempre significa salir, tambien durante una subida. */
static volatile bool g_quit = false;
/* Mientras hay una barra activa, la operacion es duena de la pantalla: el
   bucle principal no debe redibujar encima (parpadeo descarga/principal). */
static volatile bool g_operation = false;
/* B cancela la operacion en curso y se comprueba en cada bloque/paso. */
static volatile bool g_cancel = false;

/* La pagina va embebida en el ejecutable: asi no dependemos de que RomFS
   este montado ni de fseek/ftell en el dispositivo romfs:. */

typedef struct {
    char    dest[MAX_PATH];      /* Carpeta donde se guardan las subidas */
    char    last_name[MAX_NAME];
    unsigned long long last_size;
    bool    have_last;
    bool    last_ok;
    char    notice[160];
    u64     notice_until;
    u64     diag_recv_ms;
    u64     diag_write_ms;
    unsigned diag_calls;
    unsigned diag_write_calls;
    unsigned long long diag_written;
    int     diag_rcvbuf;
    u32     last_crc;
    bool    crc_ok;
    bool    crc_failed;          /* el ultimo envio fallo por CRC */
    bool    notice_err;          /* el aviso actual es un error */
    unsigned last_secs;          /* duracion del ultimo envio, en segundos */
    /* Historial que se pinta abajo del todo en la pantalla baja. */
    char    action_log[ACTION_LOG_LINES][160];
    bool    action_err[ACTION_LOG_LINES];
    int     action_next;
    int     action_count;
} AppState;

typedef struct {
    int     fd;
    bool    listening;
    bool    transferring;
    u64     transfer_start;      /* instante en que empezo el envio actual */
    u32    *soc_buf;
    u64     next_retry;
    AppState *state;
} Server;

/* Cliente whose headers are being read without blocking. */
typedef struct {
    bool    used;
    int     fd;
    char    hdr[CLIENT_HDR];
    size_t  len;
    size_t  body_off;
    size_t  body_len;
    size_t  need_body;           /* bytes totals esperados en peticiones /api */
    bool    hdr_done;
    u64     deadline;
} ClientSlot;

static ClientSlot g_slots[MAX_CLIENTS];

/* Cola circular de 8 bloques, como include/circular_queue.hh de 3hs.
   El lector copia cada bloque y sigue recibiendo: nunca espera a la SD.
   Un unico hilo drena la cola con FSFILE_Write(..., FS_WRITE_FLUSH). */
#define WQ_SLOTS        8

typedef struct {
    char    data[WRITE_CHUNK];
    size_t  len;
} WQItem;

typedef struct {
    WQItem    items[WQ_SLOTS];
    int       head, tail, count;
    char      acc[WRITE_CHUNK];
    size_t    acc_used;
    u64       offset;
    bool      quit, failed;
    char      err[128];
    LightLock lock;
    CondVar   have_space, have_data;
    Thread    thread;
    Handle    file;
    AppState *st;
} WriteQueue;

/* ------------------------------------------------------------------ */
/* Utilidades generales                                                */
/* ------------------------------------------------------------------ */

static void set_notice_v(AppState *st, bool err, const char *fmt, va_list ap)
{
    char line[160];

    vsnprintf(line, sizeof(line), fmt, ap);
    snprintf(st->notice, sizeof(st->notice), "%s", line);
    st->notice_until = osGetTime() + NOTICE_MS;
    st->notice_err = err;

    /* Circular: el aviso mas reciente siempre esta en la ultima linea. */
    snprintf(st->action_log[st->action_next],
             sizeof(st->action_log[0]), "%s", line);
    st->action_err[st->action_next] = err;
    st->action_next = (st->action_next + 1) % ACTION_LOG_LINES;
    if (st->action_count < ACTION_LOG_LINES)
        st->action_count++;
}

static void set_notice(AppState *st, const char *fmt, ...)
{
    va_list ap;
    va_start(ap, fmt);
    set_notice_v(st, false, fmt, ap);
    va_end(ap);
}

/* Avisos de error se pintan en rojo en la pantalla baja. */
static void set_error_notice(AppState *st, const char *fmt, ...)
{
    va_list ap;
    va_start(ap, fmt);
    set_notice_v(st, true, fmt, ap);
    va_end(ap);
}

/* B se lee dentro de los bucles de SD/red; el hilo ZIP tambien lo usa porque
   el hilo principal esta bloqueado en threadJoin(). */
static bool op_cancelled(void)
{
    hidScanInput();
    if (hidKeysDown() & KEY_B)
        g_cancel = true;
    return g_cancel;
}

static void op_begin(void)
{
    g_cancel = false;
    g_operation = true;
}

static void op_end(void)
{
    g_cancel = false;
    g_operation = false;
}

static bool remove_path(const char *path);

static bool join_path(char *out, size_t cap, const char *a, const char *b)
{
    size_t len = strlen(a);
    bool slash = len > 0 && a[len - 1] == '/';
    int n = slash ? snprintf(out, cap, "%s%s", a, b)
                  : snprintf(out, cap, "%s/%s", a, b);
    return n >= 0 && (size_t)n < cap;
}

static void fmt_size(char *out, size_t cap, unsigned long long bytes)
{
    if (bytes < 1024ULL) {
        snprintf(out, cap, "%llu B", bytes);
    } else if (bytes < 1024ULL * 1024ULL) {
        snprintf(out, cap, "%.1f KB", (double)bytes / 1024.0);
    } else if (bytes < 1024ULL * 1024ULL * 1024ULL) {
        snprintf(out, cap, "%.1f MB", (double)bytes / (1024.0 * 1024.0));
    } else {
        snprintf(out, cap, "%.2f GB", (double)bytes / (1024.0 * 1024.0 * 1024.0));
    }
}

/* CRC-32 (IEEE 802.3), el mismo que calcula la pagina web. */
static u32 g_crc_table[256];

static void crc32_init(void)
{
    for (u32 i = 0; i < 256; ++i) {
        u32 c = i;
        for (int k = 0; k < 8; ++k)
            c = (c & 1) ? (0xEDB88320u ^ (c >> 1)) : (c >> 1);
        g_crc_table[i] = c;
    }
}

static u32 crc32_update(u32 crc, const void *data, size_t len)
{
    const u8 *p = (const u8 *)data;

    while (len--)
        crc = g_crc_table[(crc ^ *p++) & 0xFF] ^ (crc >> 8);
    return crc;
}

/* Imprime como maximo maxlen caracteres. Es importante no dejar que el
   console de libctru haga scroll: su rutina de desplazamiento deja una
   mancha diagonal en la pantalla. */
static void print_tail(const char *s, int maxlen)
{
    int len = (int)strlen(s);
    if (maxlen < 4)
        maxlen = 4;
    if (len > maxlen) {
        printf("...%s", s + len - (maxlen - 3));
    } else {
        printf("%s", s);
    }
}

static bool ensure_dir(const char *path)
{
    char tmp[MAX_PATH];
    struct stat st;

    if (snprintf(tmp, sizeof(tmp), "%s", path) >= (int)sizeof(tmp))
        return false;

    for (char *p = tmp + 1; *p; ++p) {
        if (*p == '/') {
            *p = '\0';
            mkdir(tmp, 0777);
            *p = '/';
        }
    }
    mkdir(tmp, 0777);

    return stat(path, &st) == 0 && S_ISDIR(st.st_mode);
}

/* ------------------------------------------------------------------ */
/* Dibujo de la interfaz                                               */
/* ------------------------------------------------------------------ */

/* consoleInit desactiva el doble buffer y guarda un puntero fijo al
   framebuffer. Con doble buffer hay que actualizar ese puntero despues
   de cada swap; si no, se pinta sobre la pantalla que se esta mostrando
   y aparece la mancha diagonal. */
static void refresh_console_buffers(void)
{
    g_top.frameBuffer =
        (u16 *)gfxGetFramebuffer(GFX_TOP, GFX_LEFT, NULL, NULL);
    g_bottom.frameBuffer =
        (u16 *)gfxGetFramebuffer(GFX_BOTTOM, GFX_LEFT, NULL, NULL);
}

/* Se usa tanto en el bucle principal como durante una transferencia: sin
   el swap dentro de handle_upload el progreso se dibuja pero no se ve. */
static void present_frame(void)
{
    gfxFlushBuffers();
    gfxSwapBuffers();
    refresh_console_buffers();
    gspWaitForVBlank();
}

static void draw_top(AppState *st, Server *srv)
{
    consoleSelect(&g_top);
    printf("\x1b[2J\x1b[H");

    printf("%s=== EXPLORER3DS - ARCHIVOS 3DS === por dmlan%s\n",
           CONSOLE_CYAN, CONSOLE_RESET);
    printf("\n");
    printf("WiFi: %s\n", srv->listening ? "conectado" : "sin conexion");
    printf("IP:   %s\n", g_ip);
    printf("PC:   http://%s:%d/\n", g_ip, PORT);
    printf("\n");
    printf("Destino: ");
    print_tail(st->dest, 37);
    printf("\n\n");

    if (srv->listening) {
        printf("%sEsperando archivos...%s\n", CONSOLE_GREEN, CONSOLE_RESET);
    } else {
        printf("%sConectate al WiFi y espera...%s\n", CONSOLE_YELLOW, CONSOLE_RESET);
    }

    if (st->have_last) {
        char size[32];
        fmt_size(size, sizeof(size), st->last_size);
        printf("\n");
        printf("Ultimo: ");
        print_tail(st->last_name, 38);
        printf("\n");
        printf("%s", size);
        if (srv->transferring) {
            /* Durante la subida el resultado anterior ya no aplica: sin
               esto se veia "ERROR ENVIO FALLIDO" del envio anterior. */
            printf(" / %sENVIANDO...%s\n", CONSOLE_YELLOW, CONSOLE_RESET);
            printf("Tiempo: %u s\n",
                   (unsigned)((osGetTime() - srv->transfer_start) / 1000));
        } else {
            if (st->last_ok)
                printf(" / %sGUARDADO%s\n", CONSOLE_GREEN, CONSOLE_RESET);
            else
                printf(" / %sERROR%s\n", CONSOLE_RED, CONSOLE_RESET);
            if (st->last_ok) {
                printf("%sCRC OK %08lX%s\n", CONSOLE_GREEN,
                       (unsigned long)st->last_crc, CONSOLE_RESET);
            } else if (st->crc_failed) {
                printf("%sCRC MAL - archivo borrado%s\n", CONSOLE_RED, CONSOLE_RESET);
            } else {
                printf("%sENVIO FALLIDO%s\n", CONSOLE_RED, CONSOLE_RESET);
            }
            printf("Tiempo: %u s\n", st->last_secs);
        }
        if (st->diag_calls) {
            printf("Red %llums/%u SD %llums/%u\n",
                   (unsigned long long)st->diag_recv_ms, st->diag_calls,
                   (unsigned long long)st->diag_write_ms,
                   st->diag_write_calls);
            if (st->diag_write_calls) {
                printf("Bloque SD %llu B\n",
                       st->diag_written / st->diag_write_calls);
            }
            printf("Win TCP %d B\n", st->diag_rcvbuf);
        }
    }

    printf("\n");
    printf("START: salir\n");
}

/* Las entradas del historial pueden ser largas: se parten por palabras y
   las continuaciones se indentan para leerse como una sola accion. */
static void print_wrapped(const char *s, int width)
{
    const char *p = s;
    int col = 0;

    while (*p) {
        size_t n = strcspn(p, " \t\r\n");

        while ((int)n > width - 2) {
            if (col) {
                printf("\n  ");
                col = 2;
            }
            printf("%.*s", width - 2, p);
            col += width - 2;
            p += width - 2;
            n = strcspn(p, " \t\r\n");
        }
        if (col && col + 1 + (int)n > width) {
            printf("\n  ");
            col = 2;
        } else if (col) {
            putchar(' ');
            col++;
        }
        printf("%.*s", (int)n, p);
        col += (int)n;
        p += n;
        while (*p == ' ' || *p == '\t' || *p == '\r' || *p == '\n')
            p++;
    }
    printf("\n");
}

/* Pantalla baja: solo destino, aviso, Historial y START: salir. */
static void draw_bottom(AppState *st)
{
    int i;
    bool show_notice = st->notice[0] && osGetTime() < st->notice_until;

    consoleSelect(&g_bottom);
    printf("\x1b[2J\x1b[H");

    printf("%sCARPETA DESTINO%s\n", CONSOLE_CYAN, CONSOLE_RESET);
    printf("Actual: ");
    print_tail(st->dest, 31);
    printf("\n");

    if (show_notice) {
        printf("%s", st->notice_err ? CONSOLE_RED : CONSOLE_YELLOW);
        print_wrapped(st->notice, 38);
        printf("%s", CONSOLE_RESET);
    }

    printf("\n%sHistorial%s\n", CONSOLE_GREEN, CONSOLE_RESET);
    for (i = 0; i < ACTION_LOG_LINES; ++i) {
        int idx;

        if (i >= st->action_count)
            continue;
        idx = (st->action_next - st->action_count + i + ACTION_LOG_LINES) %
              ACTION_LOG_LINES;
        printf("%s", st->action_err[idx] ? CONSOLE_RED : CONSOLE_RESET);
        print_wrapped(st->action_log[idx], 38);
        printf("%s", CONSOLE_RESET);
    }

    printf("\nSTART: salir\n");
}

static void draw_transfer(Server *srv, const char *name,
                          unsigned long long done, unsigned long long total,
                          unsigned long long speed)
{
    char a[32], b[32], s[32];
    unsigned secs = (unsigned)((osGetTime() - srv->transfer_start) / 1000);
    int pct = 0, cells = 0, i;

    if (total > 0)
        pct = (int)((double)done * 100.0 / (double)total);
    if (pct > 100)
        pct = 100;
    cells = pct * 28 / 100;

    fmt_size(a, sizeof(a), done);
    fmt_size(b, sizeof(b), total);
    fmt_size(s, sizeof(s), speed);

    /* Con doble buffer hay que repintar tambien la pantalla superior: si no,
       el swap alterna entre la imagen anterior y la de progreso (parpadeo). */
    draw_top(srv->state, srv);
    consoleSelect(&g_bottom);
    printf("\x1b[2J\x1b[H");
    printf("%sRECIBIENDO ARCHIVO%s\n", CONSOLE_GREEN, CONSOLE_RESET);
    printf("Archivo: ");
    print_tail(name, 29);
    printf("\n");
    printf("%s / %s\n", a, b);
    putchar('[');
    for (i = 0; i < 28; ++i)
        putchar(i < cells ? '#' : '.');
    printf("] %d%%\n", pct);
    printf("Velocidad: %s/s\n", s);
    printf("Tiempo: %u s\n", secs);
    printf("\n");
    printf("No cierres la app.\n");
    printf("B: cancelar   START: salir\n");
}

/* Las operaciones del explorador se ejecutan en el mismo hilo que el
   servidor, asi que pintamos el avance antes de seguir bloqueando la SD.
   Con pct < 0 se dibuja solo el texto (operaciones sin progreso). */
static void draw_operation_progress(Server *srv, const char *op, int pct)
{
    int cells = 0, i;

    /* Repintamos la pantalla superior en cada swap; si no, el otro buffer
       conserva la pantalla normal y se ve un parpadeo continuo. */
    if (srv)
        draw_top(srv->state, srv);
    consoleSelect(&g_bottom);
    printf("\x1b[2J\x1b[H");
    printf("%sOPERACION EN LA SD%s\n", CONSOLE_YELLOW, CONSOLE_RESET);
    printf("  ");
    print_tail(op, 36);
    printf("\n\n");
    if (pct >= 0) {
        if (pct > 100)
            pct = 100;
        cells = pct * 28 / 100;
        putchar('[');
        for (i = 0; i < 28; ++i)
            putchar(i < cells ? '#' : '.');
        printf("] %d%%\n", pct);
    }
    printf("\nNo cierres la app hasta que termine.\n");
    printf("B: cancelar\n");
    present_frame();
}

static void draw_operation(Server *srv, const char *op)
{
    draw_operation_progress(srv, op, -1);
}

/* ------------------------------------------------------------------ */
/* Red y HTTP                                                          */
/* ------------------------------------------------------------------ */

static bool net_try_start(Server *srv)
{
    u32 status = 0;
    struct in_addr ip, netmask, broadcast;
    int yes = 1;
    struct sockaddr_in addr;

    ACU_GetStatus(&status);
    if (status != 3)
        return false;

    srv->soc_buf = (u32 *)memalign(SOC_ALIGN, SOC_BUFFERSIZE);
    if (!srv->soc_buf) {
        set_error_notice(srv->state, "#red> sin memoria para la red");
        return false;
    }

    if (R_FAILED(socInit(srv->soc_buf, SOC_BUFFERSIZE))) {
        free(srv->soc_buf);
        srv->soc_buf = NULL;
        set_error_notice(srv->state, "#red> no se pudo iniciar SOCU");
        return false;
    }

    /* gethostid() solo es fiable despues de socInit(). Ademas, en algunas
       configuraciones devuelve 255.255.255.255; usamos SOCU_GetIPInfo y
       validamos el resultado antes de mostrarlo. */
    if (SOCU_GetIPInfo(&ip, &netmask, &broadcast) != 0 ||
        ip.s_addr == 0 || ip.s_addr == htonl(0xFFFFFFFF)) {
        socExit();
        free(srv->soc_buf);
        srv->soc_buf = NULL;
        set_error_notice(srv->state, "#red> IP de WiFi no valida");
        return false;
    }
    snprintf(g_ip, sizeof(g_ip), "%s", inet_ntoa(ip));

    srv->fd = socket(AF_INET, SOCK_STREAM, IPPROTO_IP);
    if (srv->fd < 0) {
        socExit();
        free(srv->soc_buf);
        srv->soc_buf = NULL;
        set_error_notice(srv->state, "#red> no se pudo crear el socket");
        return false;
    }

    setsockopt(srv->fd, SOL_SOCKET, SO_REUSEADDR, &yes, sizeof(yes));

    /* La ventana TCP se negocia en el SYN-ACK, antes de accept(). Hay que
       agrandar el buffer AQUI (antes de bind/listen), no en el socket ya
       aceptado. El valor depende del contexto SOCU disponible. */
    {
        int bufsize = LISTEN_RCVBUF;
        setsockopt(srv->fd, SOL_SOCKET, SO_RCVBUF, &bufsize, sizeof(bufsize));
    }

    memset(&addr, 0, sizeof(addr));
    addr.sin_family = AF_INET;
    addr.sin_port = htons(PORT);
    addr.sin_addr.s_addr = htonl(INADDR_ANY);

    if (bind(srv->fd, (struct sockaddr *)&addr, sizeof(addr)) < 0 ||
        listen(srv->fd, 16) < 0) {
        close(srv->fd);
        srv->fd = -1;
        socExit();
        free(srv->soc_buf);
        srv->soc_buf = NULL;
        set_error_notice(srv->state, "#red> no se pudo abrir el puerto 8080");
        return false;
    }

    /* No bloqueamos en accept(): queremos seguir leyendo el pad. */
    fcntl(srv->fd, F_SETFL, fcntl(srv->fd, F_GETFL, 0) | O_NONBLOCK);

    srv->listening = true;
    return true;
}

/* Devuelve 1 si se puede escribir, 0 si expira, -1 si hay error. */
static int wait_writable(int fd, int timeout_ms)
{
    fd_set set;
    struct timeval tv;
    int r;

    FD_ZERO(&set);
    FD_SET(fd, &set);
    tv.tv_sec = timeout_ms / 1000;
    tv.tv_usec = (timeout_ms % 1000) * 1000;

    r = select(fd + 1, NULL, &set, NULL, &tv);
    if (r > 0 && FD_ISSET(fd, &set))
        return 1;
    return r < 0 ? -1 : 0;
}

static int send_all(int fd, const void *buf, size_t len)
{
    const char *p = (const char *)buf;
    size_t left = len;

    while (left > 0) {
        int n = send(fd, p, left, 0);
        if (n < 0) {
            if (errno == EINTR)
                continue;
            if (errno == EAGAIN || errno == EWOULDBLOCK) {
                if (wait_writable(fd, 1000) < 0)
                    return -1;
                continue;
            }
            return -1;
        }
        if (n == 0)
            return -1;
        p += n;
        left -= (size_t)n;
    }
    return 0;
}

/* Escritura real en SD: la misma llamada que usa 3hs para archivos. */
static bool wq_write_block(WriteQueue *q, const char *data, size_t len)
{
    u32 written = 0;
    u64 t0 = osGetTime();
    Result r = FSFILE_Write(q->file, &written, q->offset, data,
                            (u32)len, FS_WRITE_FLUSH);

    q->st->diag_write_ms += osGetTime() - t0;
    q->st->diag_write_calls++;
    q->st->diag_written += len;
    if (R_FAILED(r)) {
        snprintf(q->err, sizeof(q->err), "Error SD %08lX", (unsigned long)r);
        return false;
    }
    if (written != len) {
        snprintf(q->err, sizeof(q->err), "Escritura incompleta en SD");
        return false;
    }
    q->offset += len;
    return true;
}

static void wq_thread(void *arg)
{
    WriteQueue *q = (WriteQueue *)arg;

    for (;;) {
        LightLock_Lock(&q->lock);
        while (q->count == 0 && !q->quit)
            CondVar_Wait(&q->have_data, &q->lock);
        if (q->quit && q->count == 0) {
            LightLock_Unlock(&q->lock);
            break;
        }
        /* Al haber contado menos, solo queda un hueco libre: nadie puede
           sobrescribir este item mientras se esta escribiendo. */
        WQItem *it = &q->items[q->tail];
        q->tail = (q->tail + 1) % WQ_SLOTS;
        q->count--;
        CondVar_Signal(&q->have_space);
        size_t len = it->len;
        const char *data = it->data;
        LightLock_Unlock(&q->lock);

        if (!wq_write_block(q, data, len)) {
            LightLock_Lock(&q->lock);
            q->failed = true;
            CondVar_Broadcast(&q->have_space);
            LightLock_Unlock(&q->lock);
        }
    }
}

static void wq_init(WriteQueue *q, AppState *st, Handle file)
{
    static u32 stack[0x8000] __attribute__((aligned(8)));

    memset(q, 0, sizeof(*q));
    q->st = st;
    q->file = file;
    q->acc_used = 0;
    q->offset = 0;
    q->head = q->tail = q->count = 0;
    LightLock_Init(&q->lock);
    CondVar_Init(&q->have_space);
    CondVar_Init(&q->have_data);
    q->thread = threadCreate(wq_thread, q, sizeof(stack), 0x20, 0, false);
}

static bool wq_submit(WriteQueue *q, const char *data, size_t len,
                      char *err, size_t errcap)
{
    LightLock_Lock(&q->lock);
    while (q->count == WQ_SLOTS && !q->failed)
        CondVar_Wait(&q->have_space, &q->lock);
    if (q->failed) {
        snprintf(err, errcap, "%s", q->err);
        LightLock_Unlock(&q->lock);
        return false;
    }
    WQItem *it = &q->items[q->head];
    it->len = len;
    memcpy(it->data, data, len);
    q->head = (q->head + 1) % WQ_SLOTS;
    q->count++;
    CondVar_Signal(&q->have_data);
    LightLock_Unlock(&q->lock);
    return true;
}

/* Juntamos los trozos TCP en bloques de 64 KB y los metemos en la cola. */
static bool wq_write(WriteQueue *q, const char *data, size_t len,
                     char *err, size_t errcap)
{
    size_t off = 0;

    while (off < len) {
        size_t space = WRITE_CHUNK - q->acc_used;
        size_t take = len - off;
        if (take > space)
            take = space;
        memcpy(q->acc + q->acc_used, data + off, take);
        q->acc_used += take;
        off += take;
        if (q->acc_used == WRITE_CHUNK) {
            if (!wq_submit(q, q->acc, WRITE_CHUNK, err, errcap))
                return false;
            q->acc_used = 0;
        }
    }
    return true;
}

static bool wq_flush(WriteQueue *q, char *err, size_t errcap)
{
    if (q->acc_used == 0)
        return !q->failed;
    if (!wq_submit(q, q->acc, q->acc_used, err, errcap))
        return false;
    q->acc_used = 0;
    return true;
}

static bool wq_finish(WriteQueue *q)
{
    LightLock_Lock(&q->lock);
    q->quit = true;
    CondVar_Broadcast(&q->have_data);
    LightLock_Unlock(&q->lock);
    if (q->thread)
        threadJoin(q->thread, U64_MAX);
    return !q->failed;
}

/* Devuelve 1 si hay datos, 0 si expira, -1 si hay error. */
static int wait_readable(int fd, int timeout_ms)
{
    fd_set set;
    struct timeval tv;
    int r;

    FD_ZERO(&set);
    FD_SET(fd, &set);
    tv.tv_sec = timeout_ms / 1000;
    tv.tv_usec = (timeout_ms % 1000) * 1000;

    r = select(fd + 1, &set, NULL, NULL, &tv);
    if (r > 0 && FD_ISSET(fd, &set))
        return 1;
    return r < 0 ? -1 : 0;
}

/* Cierre ordenado: si el navegador ha enviado otra peticion y cerramos con
   datos sin leer, SOCU envia un RST y Firefox muestra "conexion reiniciada". */
static void close_client(int fd)
{
    char tmp[256];

    shutdown(fd, SHUT_WR);
    for (int i = 0; i < 10 && wait_readable(fd, 50) > 0; ++i) {
        int n = recv(fd, tmp, sizeof(tmp), 0);
        if (n <= 0)
            break;
    }
    close(fd);
}

/* Busca una cabecera (insensible a mayusculas). El valor se devuelve
   en un buffer estatico: copiarlo antes de llamar a esta funcion otra vez. */
static const char *find_header(const char *hdr, size_t len, const char *name)
{
    /* 512 no bastaba para una ruta de 512 bytes codificada como %XX. */
    static char value[2048];
    const char *term = strstr(hdr, "\r\n\r\n");
    const char *end = term ? term + 4 : hdr + len;
    const char *line = strstr(hdr, "\r\n");
    size_t nlen = strlen(name);

    if (!line || line >= end)
        return NULL;
    line += 2;

    while (line < end) {
        const char *e = strstr(line, "\r\n");
        const char *colon;
        size_t llen, vlen;

        if (!e || e >= end)
            break;
        llen = (size_t)(e - line);
        colon = memchr(line, ':', llen);
        /* Igualdad exacta: si no, "X-File-CRC" tambien aceptaba
           "X-File-CRC-Total" y el CRC salia mal. */
        if (colon && (size_t)(colon - line) == nlen &&
            !strncasecmp(line, name, nlen)) {
            const char *v = colon + 1;
            while (v < e && (*v == ' ' || *v == '\t'))
                v++;
            vlen = (size_t)(e - v);
            if (vlen >= sizeof(value))
                vlen = sizeof(value) - 1;
            memcpy(value, v, vlen);
            value[vlen] = '\0';
            return value;
        }
        line = e + 2;
    }
    return NULL;
}

static int hexval(char c)
{
    if (c >= '0' && c <= '9') return c - '0';
    if (c >= 'a' && c <= 'f') return c - 'a' + 10;
    if (c >= 'A' && c <= 'F') return c - 'A' + 10;
    return -1;
}

static void url_decode_n(char *dst, size_t cap, const char *src, size_t len)
{
    size_t j = 0;

    for (size_t i = 0; i < len && j + 1 < cap; ++i) {
        if (src[i] == '%' && i + 2 < len) {
            int hi = hexval(src[i + 1]);
            int lo = hexval(src[i + 2]);
            if (hi >= 0 && lo >= 0) {
                dst[j++] = (char)((hi << 4) | lo);
                i += 2;
                continue;
            }
        }
        /* application/x-www-form-urlencoded: '+' significa espacio. */
        dst[j++] = src[i] == '+' ? ' ' : src[i];
    }
    dst[j] = '\0';
}

static void url_decode(char *dst, size_t cap, const char *src)
{
    url_decode_n(dst, cap, src, strlen(src));
}

static void sanitize_name(char *name)
{
    char *slash;
    size_t i, j = 0;

    slash = strrchr(name, '/');
    if (slash)
        memmove(name, slash + 1, strlen(slash + 1) + 1);
    slash = strrchr(name, '\\');
    if (slash)
        memmove(name, slash + 1, strlen(slash + 1) + 1);

    for (i = 0; name[i]; ++i) {
        unsigned char c = (unsigned char)name[i];
        if (c < 0x20 || c == 0x7f || strchr("<>:\"/\\|?*", c))
            name[j++] = '_';
        else
            name[j++] = (char)c;
    }
    name[j] = '\0';

    while (j > 0 && (name[j - 1] == ' ' || name[j - 1] == '.'))
        name[--j] = '\0';

    if (j == 0)
        strcpy(name, "archivo.bin");
    else if (j > 100) {
        j = 100;
        while (j > 0 && ((unsigned char)name[j - 1] & 0x80))
            --j;
        name[j] = '\0';
        if (j == 0)
            strcpy(name, "archivo.bin");
    }
}

/* Evita sobrescribir: si existe, añade _1, _2, ... antes de la extension. */
static void make_unique_path(char *out, size_t cap, const char *dest,
                             const char *name)
{
    const char *dot = strrchr(name, '.');
    char fname[MAX_NAME];
    struct stat st;

    if (dot && dot > name) {
        int stem = (int)(dot - name);
        for (int i = 0; i < 1000; ++i) {
            if (i == 0)
                snprintf(fname, sizeof(fname), "%s", name);
            else
                snprintf(fname, sizeof(fname), "%.*s_%d%s",
                         stem, name, i, dot);
            if (join_path(out, cap, dest, fname) && stat(out, &st) != 0)
                return;
        }
    } else {
        for (int i = 0; i < 1000; ++i) {
            if (i == 0)
                snprintf(fname, sizeof(fname), "%s", name);
            else
                snprintf(fname, sizeof(fname), "%s_%d", name, i);
            if (join_path(out, cap, dest, fname) && stat(out, &st) != 0)
                return;
        }
    }

    /* Fallback por si todas las variantes estuvieran ocupadas. */
    snprintf(fname, sizeof(fname), "archivo_%llu.bin",
             (unsigned long long)osGetTime());
    join_path(out, cap, dest, fname);
}

static void send_simple(int fd, const char *status, const char *msg)
{
    char body[512];
    char hdr[256];
    int n;

    n = snprintf(body, sizeof(body),
                 "<!doctype html><meta charset='utf-8'><title>%s</title>"
                 "<h1>%s</h1><p>%s</p><p><a href='/'>Volver</a></p>",
                 status, status, msg);
    if (n < 0)
        return;
    if ((size_t)n >= sizeof(body))
        n = (int)sizeof(body) - 1;

    n = snprintf(hdr, sizeof(hdr),
                 "HTTP/1.1 %s\r\n"
                 "Content-Type: text/html; charset=utf-8\r\n"
                 "Content-Length: %d\r\n"
                 "Connection: close\r\n"
                 "Cache-Control: no-store\r\n\r\n",
                 status, n);
    if (n < 0 || (size_t)n >= sizeof(hdr))
        return;

    send_all(fd, hdr, strlen(hdr));
    send_all(fd, body, strlen(body));
}

/* ------------------------------------------------------------------ */
/* API del explorador de archivos                                      */
/* ------------------------------------------------------------------ */

/* Escapa un texto para meterlo dentro de una cadena JSON. Los UTF-8
   validos se copian tal cual; solo se escapan comillas, barras y
   caracteres de control. */
static size_t json_append(char *buf, size_t cap, size_t used, const char *s)
{
    for (const unsigned char *p = (const unsigned char *)s; *p; ++p) {
        unsigned char c = *p;

        if (used + 8 >= cap)
            break;
        if (c == '"' || c == '\\') {
            buf[used++] = '\\';
            buf[used++] = (char)c;
        } else if (c == '\n') {
            buf[used++] = '\\';
            buf[used++] = 'n';
        } else if (c == '\r') {
            buf[used++] = '\\';
            buf[used++] = 'r';
        } else if (c == '\t') {
            buf[used++] = '\\';
            buf[used++] = 't';
        } else if (c < 0x20) {
            used += (size_t)snprintf(buf + used, cap - used, "\\u%04x", c);
        } else {
            buf[used++] = (char)c;
        }
    }
    return used;
}

static size_t json_printf(char *buf, size_t cap, size_t used,
                          const char *fmt, ...)
{
    va_list ap;
    int n;

    if (used >= cap - 1)
        return used;
    va_start(ap, fmt);
    n = vsnprintf(buf + used, cap - used, fmt, ap);
    va_end(ap);
    if (n < 0)
        return used;
    if ((size_t)n >= cap - used)
        return cap - 1;
    return used + (size_t)n;
}

static void send_json_response(int fd, const char *status,
                               const char *body, size_t len)
{
    char hdr[256];
    int n = snprintf(hdr, sizeof(hdr),
                     "HTTP/1.1 %s\r\n"
                     "Content-Type: application/json; charset=utf-8\r\n"
                     "Content-Length: %lu\r\n"
                     "Connection: close\r\n"
                     "Cache-Control: no-store\r\n\r\n",
                     status, (unsigned long)len);

    if (n < 0 || (size_t)n >= sizeof(hdr))
        return;
    send_all(fd, hdr, strlen(hdr));
    for (size_t off = 0; off < len; ) {
        size_t chunk = len - off;
        if (chunk > 4096)
            chunk = 4096;
        if (send_all(fd, body + off, chunk) < 0)
            break;
        off += chunk;
    }
}

static void send_json_msg(int fd, const char *status, bool ok, const char *msg)
{
    char body[1024];
    size_t n = 0;

    n = json_printf(body, sizeof(body), n, "{\"ok\":%s,\"message\":\"",
                    ok ? "true" : "false");
    n = json_append(body, sizeof(body), n, msg ? msg : "");
    n = json_printf(body, sizeof(body), n, "\"}\n");
    send_json_response(fd, status, body, n);
}

/* El ZIP tarda varios segundos: respondemos con chunked para poder enviar
   el avance por la misma conexion, sin abrir sockets ni hilos extra. */
static void send_chunked_start(int fd)
{
    static const char hdr[] =
        "HTTP/1.1 200 OK\r\n"
        "Content-Type: application/json; charset=utf-8\r\n"
        "Transfer-Encoding: chunked\r\n"
        "Connection: close\r\n"
        "Cache-Control: no-store\r\n\r\n";

    send_all(fd, hdr, sizeof(hdr) - 1);
}

static void send_chunk(int fd, const char *data, size_t len)
{
    char prefix[32];
    int n = snprintf(prefix, sizeof(prefix), "%lx\r\n", (unsigned long)len);

    if (n <= 0 || (size_t)n >= sizeof(prefix))
        return;
    send_all(fd, prefix, (size_t)n);
    send_all(fd, data, len);
    send_all(fd, "\r\n", 2);
}

static void send_chunk_end(int fd)
{
    send_all(fd, "0\r\n\r\n", 5);
}

/* pct < 0 -> mensaje final; pct >= 0 -> linea de progreso. */
static void send_zip_line(int fd, bool ok, const char *label,
                          const char *msg, int pct)
{
    char line[768];
    size_t n = 0;

    if (pct < 0) {
        n = json_printf(line, sizeof(line), n, "{\"ok\":%s,\"message\":\"",
                        ok ? "true" : "false");
        n = json_append(line, sizeof(line), n, msg ? msg : "");
        n = json_printf(line, sizeof(line), n, "\"}\n");
    } else {
        if (pct > 100)
            pct = 100;
        n = json_printf(line, sizeof(line), n, "{\"pct\":%d,\"label\":\"", pct);
        n = json_append(line, sizeof(line), n, label ? label : "");
        n = json_printf(line, sizeof(line), n, "\"}\n");
    }
    send_chunk(fd, line, n);
}

typedef struct {
    Server  *srv;
    int      fd;
    u64      done, total;
    u64      last_ms;
} ZipProgress;

/* Pinta la barra en la 3DS y envia una linea al navegador. `done` y `total`
   cuentan bytes (comprimir) o pasos de 100 por entrada (extraer). Se limita
   a un paquete cada 80 ms para no saturar la consola. */
static void zip_report(ZipProgress *p, const char *label,
                       u64 done, u64 total, bool force)
{
    u64 now;
    int pct;

    if (!p)
        return;
    pct = total ? (int)(done * 100ULL / total) : 0;
    if (pct > 100)
        pct = 100;
    now = osGetTime();
    if (!force && p->last_ms && now - p->last_ms < 80)
        return;
    p->last_ms = now;

    draw_operation_progress(p->srv, label, pct);
    if (p->fd >= 0)          /* -1: ZIP interno para una descarga */
        send_zip_line(p->fd, false, label, NULL, pct);
}

/* Extrae el destino de la linea de peticion: "/api/list?path=...". */
static bool request_target(const char *hdr, char *out, size_t cap)
{
    const char *sp = strchr(hdr, ' ');
    const char *start, *end;
    size_t n;

    if (!sp)
        return false;
    start = sp + 1;
    end = strchr(start, ' ');
    n = end ? (size_t)(end - start) : strlen(start);
    if (n == 0 || n >= cap)
        return false;
    memcpy(out, start, n);
    out[n] = '\0';
    return true;
}

/* Lee una clave de un cuerpo application/x-www-form-urlencoded o de una
   query string. Con nth>0 se pueden leer varias rutas repetidas. */
static bool form_value(const char *body, size_t len, const char *key,
                       int nth, char *out, size_t cap)
{
    size_t pos = 0;
    size_t klen = strlen(key);
    int found = 0;

    while (pos < len) {
        size_t end = pos;
        while (end < len && body[end] != '&')
            end++;
        if (end - pos > klen && body[pos + klen] == '=' &&
            !strncmp(body + pos, key, klen)) {
            if (found == nth) {
                url_decode_n(out, cap, body + pos + klen + 1,
                             end - pos - klen - 1);
                return true;
            }
            found++;
        }
        pos = end + 1;
    }
    return false;
}

/* Normaliza una ruta de la SD: siempre absoluta, sin //, sin . ni .. y
   sin caracteres prohibidos por FAT32. Nunca sube de la raiz. */
static bool normalize_path(char *out, size_t cap, const char *in)
{
    size_t o = 0;

    if (!in || in[0] != '/' || cap < 2)
        return false;
    out[o++] = '/';

    for (const char *p = in + 1; ; ) {
        const char *seg = p;
        size_t n;

        while (*p && *p != '/') {
            unsigned char c = (unsigned char)*p;
            if (c < 0x20 || c == 0x7f || strchr("<>:\"/\\|?*", c))
                return false;
            p++;
        }
        n = (size_t)(p - seg);
        if (n == 0 || (n == 1 && seg[0] == '.')) {
            if (!*p)
                break;
            p++;
            continue;
        }
        if (n == 2 && seg[0] == '.' && seg[1] == '.') {
            if (o > 1) {
                while (o > 1 && out[o - 1] != '/')
                    o--;
                if (o > 1)
                    o--;
            }
            if (!*p)
                break;
            p++;
            continue;
        }
        if (n >= MAX_NAME || o + n + 2 > cap)
            return false;
        if (o > 1)
            out[o++] = '/';
        memcpy(out + o, seg, n);
        o += n;
        if (!*p)
            break;
        p++;
    }
    out[o] = '\0';
    if (o == 0)
        out[0] = '/';
    return true;
}

static const char *path_basename(const char *path)
{
    const char *slash = strrchr(path, '/');
    return slash ? slash + 1 : path;
}

/* Nombre corto de los elementos afectados para el historial: el primero y,
   si hay mas, cuantos le acompanan. */
static void sources_label(char *out, size_t cap,
                          char srcs[MAX_OP_SOURCES][MAX_PATH], int n)
{
    if (n <= 0)
        snprintf(out, cap, "elementos");
    else if (n == 1)
        snprintf(out, cap, "%s", path_basename(srcs[0]));
    else
        snprintf(out, cap, "%s (+%d)", path_basename(srcs[0]), n - 1);
}

static void path_parent(char *out, size_t cap, const char *path)
{
    size_t len = strlen(path);

    while (len > 1 && path[len - 1] == '/')
        len--;
    while (len > 1 && path[len - 1] != '/')
        len--;
    if (len > 1)
        len--;
    if (len < 1)
        len = 1;
    if (len >= cap)
        len = cap - 1;
    memcpy(out, path, len);
    out[len] = '\0';
}

/* Copia un archivo en bloques de 32 KB (la SD nunca se llena la RAM). */
static bool copy_file_simple(const char *src, const char *dst)
{
    static char buf[32768];
    FILE *in, *out;
    size_t r;
    bool ok = true;

    in = fopen(src, "rb");
    if (!in)
        return false;
    out = fopen(dst, "wb");
    if (!out) {
        fclose(in);
        return false;
    }
    while ((r = fread(buf, 1, sizeof(buf), in)) > 0) {
        if (op_cancelled() || fwrite(buf, 1, r, out) != r) {
            ok = false;
            break;
        }
    }
    if (ferror(in))
        ok = false;
    if (fclose(out) != 0)
        ok = false;
    fclose(in);
    if (!ok)
        remove(dst);
    return ok;
}

/* Copia archivos y carpetas de forma recursiva dentro del mismo destino. */
static bool copy_path(const char *src, const char *dst_dir, int depth)
{
    struct stat st;
    char base[MAX_NAME], target[MAX_PATH];
    DIR *d;
    struct dirent *e;

    if (depth > 12 || stat(src, &st) != 0)
        return false;
    snprintf(base, sizeof(base), "%s", path_basename(src));
    make_unique_path(target, sizeof(target), dst_dir, base);

    if (!S_ISDIR(st.st_mode))
        return copy_file_simple(src, target);

    if (mkdir(target, 0777) != 0)
        return false;
    d = opendir(src);
    if (!d)
        return false;
    while ((e = readdir(d)) != NULL) {
        char child[MAX_PATH];

        if (!strcmp(e->d_name, ".") || !strcmp(e->d_name, ".."))
            continue;
        if (!join_path(child, sizeof(child), src, e->d_name)) {
            closedir(d);
            return false;
        }
        if (op_cancelled() || !copy_path(child, target, depth + 1)) {
            closedir(d);
            remove_path(target);   /* deja el estado anterior al cancelar */
            return false;
        }
    }
    closedir(d);
    if (op_cancelled()) {
        remove_path(target);
        return false;
    }
    return true;
}

static bool remove_path(const char *path)
{
    struct stat st;
    DIR *d;
    struct dirent *e;

    if (stat(path, &st) != 0)
        return false;
    if (!S_ISDIR(st.st_mode))
        return remove(path) == 0;

    d = opendir(path);
    if (!d)
        return false;
    while ((e = readdir(d)) != NULL) {
        char child[MAX_PATH];

        if (!strcmp(e->d_name, ".") || !strcmp(e->d_name, ".."))
            continue;
        if (!join_path(child, sizeof(child), path, e->d_name)) {
            closedir(d);
            return false;
        }
        if (!remove_path(child)) {
            closedir(d);
            return false;
        }
    }
    closedir(d);
    return rmdir(path) == 0;
}

/* Intenta rename() de newlib y, si no funciona, la API FS de libctru. */
static bool rename_path(const char *src, const char *dst)
{
    struct stat st;
    uint16_t a[MAX_PATH], b[MAX_PATH];
    FS_Path pa, pb;
    ssize_t la, lb;
    Result r;

    if (rename(src, dst) == 0)
        return true;
    if (stat(src, &st) != 0)
        return false;

    la = utf8_to_utf16(a, (const uint8_t *)src, strlen(src));
    lb = utf8_to_utf16(b, (const uint8_t *)dst, strlen(dst));
    if (la < 0 || lb < 0 || la >= MAX_PATH - 1 || lb >= MAX_PATH - 1)
        return false;
    a[la] = 0;
    b[lb] = 0;
    pa = fsMakePath(PATH_UTF16, a);
    pb = fsMakePath(PATH_UTF16, b);

    if (S_ISDIR(st.st_mode)) {
        r = FSUSER_RenameDirectory(ARCHIVE_SDMC, pa, ARCHIVE_SDMC, pb);
        return R_SUCCEEDED(r);
    }
    r = FSUSER_RenameFile(ARCHIVE_SDMC, pa, ARCHIVE_SDMC, pb);
    if (R_SUCCEEDED(r))
        return true;
    /* Ultimo recurso: copiar y borrar el original. */
    if (copy_file_simple(src, dst)) {
        remove(src);
        return true;
    }
    return false;
}

typedef struct {
    char name[MAX_NAME];
    bool dir;
    unsigned long long size;
} ListEntry;

static int cmp_entry(const void *a, const void *b)
{
    const ListEntry *x = (const ListEntry *)a;
    const ListEntry *y = (const ListEntry *)b;

    if (x->dir != y->dir)
        return x->dir ? -1 : 1;
    return strcmp(x->name, y->name);
}

/* GET /api/list?path=%2F3ds -> JSON con nombre, tipo y tamano. */
static void handle_api_list(int fd, const char *query)
{
    static char path[MAX_PATH];
    static ListEntry items[MAX_LIST];
    static char json[LIST_BUF_SIZE];
    char raw[MAX_PATH], full[MAX_PATH];
    struct dirent *e;
    struct stat st;
    DIR *d;
    size_t used = 0;
    int count = 0;
    bool truncated = false;

    if (!form_value(query, strlen(query), "path", 0, raw, sizeof(raw)))
        snprintf(raw, sizeof(raw), "/");
    if (!normalize_path(path, sizeof(path), raw)) {
        send_json_msg(fd, "400 Bad Request", false, "Ruta no valida.");
        return;
    }
    d = opendir(path);
    if (!d) {
        send_json_msg(fd, "400 Bad Request", false,
                      "No se pudo abrir la carpeta.");
        return;
    }
    while ((e = readdir(d)) != NULL) {
        if (!strcmp(e->d_name, ".") || !strcmp(e->d_name, ".."))
            continue;
        if (count >= MAX_LIST) {
            truncated = true;
            break;
        }
        if (!join_path(full, sizeof(full), path, e->d_name))
            continue;
        if (stat(full, &st) != 0)
            continue;
        snprintf(items[count].name, sizeof(items[0].name), "%s", e->d_name);
        items[count].dir = S_ISDIR(st.st_mode);
        items[count].size = items[count].dir ? 0 : (unsigned long long)st.st_size;
        count++;
    }
    closedir(d);
    qsort(items, (size_t)count, sizeof(items[0]), cmp_entry);

    used = json_printf(json, sizeof(json), used, "{\"ok\":true,\"path\":\"");
    used = json_append(json, sizeof(json), used, path);
    used = json_printf(json, sizeof(json), used, "\",\"items\":[");
    for (int i = 0; i < count; ++i) {
        /* Dejamos margen de sobra para el cierre e incluso para un nombre
           de 255 bytes totalmente escapado. */
        if (used >= sizeof(json) - 2048) {
            truncated = true;
            break;
        }
        if (i)
            used = json_printf(json, sizeof(json), used, ",");
        used = json_printf(json, sizeof(json), used, "{\"n\":\"");
        used = json_append(json, sizeof(json), used, items[i].name);
        used = json_printf(json, sizeof(json), used, "\",\"d\":%s,\"s\":%llu}",
                           items[i].dir ? "true" : "false", items[i].size);
    }
    used = json_printf(json, sizeof(json), used, "],\"truncated\":%s}\n",
                       truncated ? "true" : "false");
    send_json_response(fd, "200 OK", json, used);
}

/* Nombre para la cabecera Content-Disposition. `ascii` es un fallback sin
   comillas, barras ni caracteres de control; `encoded` conserva los bytes
   UTF-8 originales codificados segun RFC 5987. */
static size_t header_plain_name(char *out, size_t cap, const char *name)
{
    size_t o = 0;

    for (; *name && o + 1 < cap; ++name) {
        unsigned char c = (unsigned char)*name;

        if (c == '"' || c == '\\' || c < 0x20 || c >= 0x7f)
            out[o++] = '_';
        else
            out[o++] = (char)c;
    }
    out[o] = '\0';
    return o;
}

static size_t header_attr_name(char *out, size_t cap, const char *name)
{
    static const char hex[] = "0123456789ABCDEF";
    size_t o = 0;

    for (; *name; ++name) {
        unsigned char c = (unsigned char)*name;
        bool safe = (c >= 'a' && c <= 'z') || (c >= 'A' && c <= 'Z') ||
                    (c >= '0' && c <= '9') ||
                    strchr("!#$&+-.^_`|~", c) != NULL;

        if (safe) {
            if (o + 1 >= cap)
                break;
            out[o++] = (char)c;
        } else {
            if (o + 3 >= cap)
                break;
            out[o++] = '%';
            out[o++] = hex[c >> 4];
            out[o++] = hex[c & 0x0f];
        }
    }
    out[o] = '\0';
    return o;
}

/* Se definen mas abajo; las usa la descarga de carpetas para montar un ZIP
   temporal sin dejarlo en la SD. */
static void zip_ensure_extension(char *name, size_t cap);
static u64 zip_plan_tree(const char *src, const char *skip, int depth);
static bool zip_add_tree(zipFile zf, const char *src, const char *rel,
                         const char *skip, int depth,
                         ZipProgress *prog, u64 *done);

/* GET /api/download?path=... -> archivo o carpeta (ZIP) en streaming. */
static void handle_api_download_inner(Server *srv, int fd, const char *query)
{
    static char buf[16384];
    char raw[MAX_PATH], path[MAX_PATH], hdr[4096];
    char fname[MAX_PATH], ascii[MAX_PATH], encoded[MAX_PATH * 3 + 1];
    char label[MAX_PATH + 16], size[32];
    char parent[MAX_PATH], tmp[MAX_PATH], final[MAX_PATH];
    char zip_name[MAX_NAME], tmp_name[MAX_NAME], source[MAX_NAME];
    unsigned long long done = 0, total;
    u64 last_draw, zip_done = 0;
    struct stat st;
    ZipProgress prog;
    zipFile zf;
    FILE *f = NULL;
    size_t r;
    bool ok = true, cancelled = false, temp_zip = false;
    int n;

    if (!form_value(query, strlen(query), "path", 0, raw, sizeof(raw)) ||
        !normalize_path(path, sizeof(path), raw) || !strcmp(path, "/")) {
        send_json_msg(fd, "400 Bad Request", false, "Ruta no valida.");
        return;
    }
    if (stat(path, &st) != 0) {
        send_json_msg(fd, "400 Bad Request", false,
                      "La ruta no existe en la SD.");
        return;
    }
    snprintf(source, sizeof(source), "%.255s", path_basename(path));

    if (S_ISDIR(st.st_mode)) {
        /* Una carpeta se baja como ZIP. Se monta en la misma carpeta con un
           nombre .tmp, se envia y luego se borra: no queda basura en la SD. */
        bool zipped;

        path_parent(parent, sizeof(parent), path);
        snprintf(zip_name, sizeof(zip_name), "%.245s", source);
        sanitize_name(zip_name);
        zip_ensure_extension(zip_name, sizeof(zip_name));
        if (!zip_name[0]) {
            send_json_msg(fd, "400 Bad Request", false,
                          "Nombre de carpeta no valido.");
            return;
        }
        make_unique_path(final, sizeof(final), parent, zip_name);
        snprintf(tmp_name, sizeof(tmp_name), ".%.245s.tmp", zip_name);
        make_unique_path(tmp, sizeof(tmp), parent, tmp_name);

        draw_operation_progress(srv, "Preparando ZIP...", 0);   /* ya hace swap */
        memset(&prog, 0, sizeof(prog));
        prog.srv = srv;
        prog.fd = -1;   /* solo pinta en la consola, sin lineas JSON */
        prog.total = zip_plan_tree(path, tmp, 0);
        if (!prog.total)
            prog.total = 1;

        zf = zipOpen(tmp, 0);
        if (!zf) {
            remove(tmp);
            if (g_cancel) {
                set_error_notice(srv->state, "#%s> cancelado", source);
                send_json_msg(fd, "400 Bad Request", false, "Descarga cancelada.");
            } else {
                set_error_notice(srv->state, "#%s> error al preparar el ZIP", source);
                send_json_msg(fd, "500 Internal Server Error", false,
                              "No se pudo crear el ZIP de la carpeta.");
            }
            return;
        }
        zipped = zip_add_tree(zf, path, source, tmp, 0, &prog, &zip_done);
        if (zipClose(zf, NULL) != ZIP_OK)
            zipped = false;
        if (!zipped || !rename_path(tmp, final)) {
            remove(tmp);
            remove(final);
            if (g_cancel) {
                set_error_notice(srv->state, "#%s> cancelado", source);
                send_json_msg(fd, "400 Bad Request", false, "Descarga cancelada.");
            } else {
                set_error_notice(srv->state, "#%s> error al preparar el ZIP", source);
                send_json_msg(fd, "500 Internal Server Error", false,
                              "No se pudo terminar el ZIP de la carpeta.");
            }
            return;
        }
        temp_zip = true;
        snprintf(fname, sizeof(fname), "%s", path_basename(final));
    } else {
        snprintf(final, sizeof(final), "%s", path);
        /* El navegador debe guardar el archivo con su nombre original, no
           con el nombre de la URL ni con "Sin confirmar". */
        snprintf(fname, sizeof(fname), "%s", source);
    }

    if (stat(final, &st) != 0 || (f = fopen(final, "rb")) == NULL) {
        if (temp_zip)
            remove(final);
        set_error_notice(srv->state, "#%s> no se pudo abrir", source);
        send_json_msg(fd, "400 Bad Request", false,
                      "No se pudo abrir el archivo.");
        return;
    }
    total = (unsigned long long)st.st_size;

    header_plain_name(ascii, sizeof(ascii), fname);
    header_attr_name(encoded, sizeof(encoded), fname);
    snprintf(label, sizeof(label), "Descargando %s", fname);

    draw_operation_progress(srv, label, 0);   /* ya hace swap */
    last_draw = osGetTime();

    n = snprintf(hdr, sizeof(hdr),
                 "HTTP/1.1 200 OK\r\n"
                 "Content-Type: application/octet-stream\r\n"
                 "Content-Length: %llu\r\n"
                 "Content-Disposition: attachment; filename=\"%s\"; "
                 "filename*=UTF-8''%s\r\n"
                 "Connection: close\r\n"
                 "Cache-Control: no-store\r\n"
                 "X-Content-Type-Options: nosniff\r\n\r\n",
                 total, ascii, encoded);
    if (n < 0 || (size_t)n >= sizeof(hdr)) {
        fclose(f);
        if (temp_zip)
            remove(final);
        set_error_notice(srv->state, "#%s> cabecera demasiado larga", source);
        send_json_msg(fd, "500 Internal Server Error", false,
                      "Cabecera demasiado larga.");
        return;
    }
    if (send_all(fd, hdr, strlen(hdr)) < 0)
        ok = false;
    while (ok && (r = fread(buf, 1, sizeof(buf), f)) > 0) {
        if (op_cancelled()) {
            cancelled = true;
            ok = false;
            break;
        }
        if (send_all(fd, buf, r) < 0) {
            ok = false;
            break;
        }
        done += (unsigned long long)r;
        if (osGetTime() - last_draw >= 200) {
            int pct = total ? (int)(done * 100ULL / total) : 100;
            if (pct > 100)
                pct = 100;
            draw_operation_progress(srv, label, pct);   /* ya hace swap */
            last_draw = osGetTime();
        }
    }
    fclose(f);

    if (cancelled) {
        draw_operation_progress(srv, "Cancelado", 100);   /* ya hace swap */
        set_error_notice(srv->state, "#%s> cancelado", source);
    } else if (ok) {
        fmt_size(size, sizeof(size), done);
        draw_operation_progress(srv, "Descargado", 100);   /* ya hace swap */
        if (temp_zip)
            set_notice(srv->state, "#%s> descargado (%s, %s)",
                       source, fname, size);
        else
            set_notice(srv->state, "#%s> descargado (%s)", source, size);
    } else {
        set_error_notice(srv->state, "#%s> descarga interrumpida", source);
    }
    if (temp_zip)
        remove(final);   /* el ZIP solo servia para la descarga */
}

/* Envolvemos la descarga para fijar la pantalla mientras dura: asi el bucle
   principal no la sustituye por la pantalla normal a mitad del stream. */
static void handle_api_download(Server *srv, int fd, const char *query)
{
    op_begin();
    handle_api_download_inner(srv, fd, query);
    op_end();
}

/* Evita copiar, mover o renombrar una carpeta dentro de si misma. */
static bool path_is_inside(const char *path, const char *dir)
{
    size_t n = strlen(dir);

    if (!strcmp(path, dir))
        return true;
    if (n == 1 && dir[0] == '/')
        return path[0] == '/';
    return !strncmp(path, dir, n) && path[n] == '/';
}

/* GET /api/dest -> carpeta de subida actual (para inicializar el explorador). */
static void handle_api_get_dest(int fd, AppState *st)
{
    char body[MAX_PATH + 128];
    size_t n = 0;

    n = json_printf(body, sizeof(body), n, "{\"ok\":true,\"path\":\"");
    n = json_append(body, sizeof(body), n, st->dest);
    n = json_printf(body, sizeof(body), n, "\"}\n");
    send_json_response(fd, "200 OK", body, n);
}

/* POST /api/dest con path=... -> la carpeta abierta en la web pasa a ser
   el destino de las subidas. */
static void handle_api_set_dest(Server *srv, int fd, const char *body, size_t len)
{
    char raw[MAX_PATH], path[MAX_PATH], msg[MAX_PATH + 64];
    struct stat st;

    if (!form_value(body, len, "path", 0, raw, sizeof(raw)) ||
        !normalize_path(path, sizeof(path), raw)) {
        send_json_msg(fd, "400 Bad Request", false, "Ruta no valida.");
        return;
    }
    if (stat(path, &st) != 0 || !S_ISDIR(st.st_mode)) {
        send_json_msg(fd, "400 Bad Request", false,
                      "La carpeta destino no existe.");
        return;
    }
    snprintf(srv->state->dest, sizeof(srv->state->dest), "%s", path);
    /* El destino ya se ve en la pantalla superior: no se añade al Historial. */
    snprintf(msg, sizeof(msg), "#%s> destino de subidas", path);
    send_json_msg(fd, "200 OK", true, msg);
}

/* ------------------------------------------------------------------ */
/* ZIP en la propia consola (zlib + minizip)                           */
/* ------------------------------------------------------------------ */

static void zip_ensure_extension(char *name, size_t cap)
{
    const char *dot = strrchr(name, '.');
    size_t n = strlen(name);

    if (!dot || strcasecmp(dot, ".zip")) {
        if (n + 5 <= cap)
            memcpy(name + n, ".zip", 5);
    }
}

/* Convierte un nombre del ZIP en una ruta relativa segura. Las entradas
   absolutas, con '..' o con caracteres de Windows se descartan. */
static bool zip_safe_relpath(char *out, size_t cap, const char *name)
{
    char tmp[MAX_PATH];
    size_t n, len;
    bool is_dir = false;

    if (!name || !*name || name[0] == '/' || name[0] == '\\' ||
        (name[0] && name[1] == ':'))
        return false;

    len = strlen(name);
    /* normalize_path() elimina la barra final de las entradas de carpeta;
       hay que conservarla para no crear un archivo con ese nombre. */
    if (name[len - 1] == '/' || name[len - 1] == '\\')
        is_dir = true;
    n = (size_t)snprintf(tmp, sizeof(tmp), "/%s", name);
    if (n >= sizeof(tmp))
        return false;
    if (!normalize_path(out, cap, tmp) || strlen(out) < 2)
        return false;
    /* Quitamos la barra inicial: queremos una ruta relativa al destino. */
    memmove(out, out + 1, strlen(out));
    if (is_dir) {
        n = strlen(out);
        if (n + 2 > cap)
            return false;
        out[n] = '/';
        out[n + 1] = '\0';
    }
    return out[0] != '\0';
}

/* Calcula el total de "pasos" de la compresion: un paso por entrada de
   carpeta y un paso por byte de los archivos (mas uno al cerrar cada uno).
   Asi una seleccion de un solo archivo grande tambien mueve la barra. */
static u64 zip_plan_tree(const char *src, const char *skip, int depth)
{
    char child[MAX_PATH];
    struct dirent *e;
    struct stat st;
    DIR *d;
    u64 count = 0;

    if (depth > 12 || stat(src, &st) != 0)
        return 0;
    if (skip && !strcmp(src, skip))
        return 0;
    if (!S_ISDIR(st.st_mode))
        return (u64)st.st_size + 1;

    d = opendir(src);
    if (!d)
        return 0;
    count = 1;   /* la propia carpeta */
    while ((e = readdir(d)) != NULL) {
        if (!strcmp(e->d_name, ".") || !strcmp(e->d_name, ".."))
            continue;
        if (!join_path(child, sizeof(child), src, e->d_name))
            continue;
        count += zip_plan_tree(child, skip, depth + 1);
    }
    closedir(d);
    return count;
}

/* Añade un archivo o carpeta (recursivamente) al ZIP abierto. `skip` es el
   archivo temporal del propio ZIP, para no meterse a si mismo. El avance se
   cuenta por bytes leídos, no solo por elementos terminados. */
static bool zip_add_tree(zipFile zf, const char *src, const char *rel,
                         const char *skip, int depth,
                         ZipProgress *prog, u64 *done)
{
    static char buf[ZIP_BUF_SIZE];
    char child_rel[MAX_PATH], child_src[MAX_PATH], dirname[MAX_PATH];
    struct stat st;
    zip_fileinfo zi;
    struct dirent *e;
    DIR *d;
    FILE *f;
    size_t r;
    u64 base = 0, bytes = 0;
    int n;

    if (depth > 12 || stat(src, &st) != 0)
        return false;
    if (op_cancelled())
        return false;
    if (skip && !strcmp(src, skip))
        return true;

    memset(&zi, 0, sizeof(zi));
    if (S_ISDIR(st.st_mode)) {
        n = snprintf(dirname, sizeof(dirname), "%s/", rel);
        if (n < 0 || (size_t)n >= sizeof(dirname))
            return false;
        if (zipOpenNewFileInZip(zf, dirname, &zi, NULL, 0, NULL, 0,
                                NULL, 0, 0) != ZIP_OK ||
            zipCloseFileInZip(zf) != ZIP_OK)
            return false;
        if (prog && done) {
            *done += 1;
            zip_report(prog, rel, *done, prog->total, false);
        }

        d = opendir(src);
        if (!d)
            return false;
        while ((e = readdir(d)) != NULL) {
            if (!strcmp(e->d_name, ".") || !strcmp(e->d_name, ".."))
                continue;
            n = snprintf(child_rel, sizeof(child_rel), "%s/%s", rel, e->d_name);
            if (n < 0 || (size_t)n >= sizeof(child_rel) ||
                !join_path(child_src, sizeof(child_src), src, e->d_name) ||
                !zip_add_tree(zf, child_src, child_rel, skip, depth + 1,
                              prog, done)) {
                closedir(d);
                return false;
            }
        }
        closedir(d);
        return true;
    }

    f = fopen(src, "rb");
    if (!f)
        return false;
    if (zipOpenNewFileInZip(zf, rel, &zi, NULL, 0, NULL, 0, NULL,
                            Z_DEFLATED, ZIP_LEVEL) != ZIP_OK) {
        fclose(f);
        return false;
    }
    if (done)
        base = *done;
    while ((r = fread(buf, 1, sizeof(buf), f)) > 0) {
        if (op_cancelled() || zipWriteInFileInZip(zf, buf, (unsigned)r) != ZIP_OK) {
            fclose(f);
            zipCloseFileInZip(zf);
            return false;
        }
        bytes += (u64)r;
        if (prog && done)
            zip_report(prog, rel, base + bytes, prog->total, false);
    }
    if (ferror(f)) {
        fclose(f);
        zipCloseFileInZip(zf);
        return false;
    }
    fclose(f);
    if (zipCloseFileInZip(zf) != ZIP_OK)
        return false;
    if (prog && done) {
        *done = base + bytes + 1;   /* el +1 cierra la entrada */
        zip_report(prog, rel, *done, prog->total, false);
    }
    return true;
}

/* Enteros little-endian de una cabecera ZIP (no hace falta alineacion). */
static u16 zip_le16(const unsigned char *p)
{
    return (u16)((unsigned)p[0] | ((unsigned)p[1] << 8));
}

static u32 zip_le32(const unsigned char *p)
{
    return (u32)p[0] | ((u32)p[1] << 8) |
           ((u32)p[2] << 16) | ((u32)p[3] << 24);
}

/* Busca el End Of Central Directory desde el final, comprobando que la
   longitud del comentario encaje con el tamano real del archivo. */
static long zip_find_eocd(FILE *fz, unsigned char eocd[22])
{
    static unsigned char b[1024];
    long size, pos;

    if (fseek(fz, 0, SEEK_END) != 0)
        return -1;
    size = ftell(fz);
    if (size < 22)
        return -1;
    pos = size;
    while (pos >= 22) {
        long start = pos - (long)sizeof(b);
        size_t n, k;

        if (start < 0)
            start = 0;
        if (fseek(fz, start, SEEK_SET) != 0)
            return -1;
        n = fread(b, 1, (size_t)(pos - start), fz);
        if (n < 4)
            return -1;
        for (k = (size_t)n - 4; ; --k) {
            long at = start + (long)k;

            if (b[k] == 0x50 && b[k + 1] == 0x4b &&
                b[k + 2] == 0x05 && b[k + 3] == 0x06 &&
                at + 22 <= size &&
                at + 22 + zip_le16(b + k + 20) == size) {
                if (fseek(fz, at, SEEK_SET) != 0)
                    return -1;
                if (fread(eocd, 1, 22, fz) != 22)
                    return -1;
                return at;
            }
            if (k == 0)
                break;
        }
        if (start == 0)
            break;
        pos = start + 4;   /* solapamiento para no partir una firma */
    }
    return -1;
}

/* Lee una entrada del directorio central y su nombre. */
static bool zip_central_at(FILE *fz, long cd_off, long *pos,
                           unsigned char h[46], char *name, size_t cap)
{
    u16 nlen, elen, clen;

    if (fseek(fz, cd_off + *pos, SEEK_SET) != 0)
        return false;
    if (fread(h, 1, 46, fz) != 46 || zip_le32(h) != 0x02014b50u)
        return false;
    nlen = zip_le16(h + 28);
    elen = zip_le16(h + 30);
    clen = zip_le16(h + 32);
    *pos += 46 + nlen + elen + clen;
    if (nlen >= cap || fread(name, 1, nlen, fz) != nlen)
        return false;
    name[nlen] = '\0';
    return true;
}

/* Extrae todas las entradas dentro de `dst`. Devuelve el numero de
   archivos, o -1 si hay error (y escribe el motivo en `reason`).
   Nunca sobreescribe: usa nombres unicos.

   Leemos el ZIP directamente en vez de usar unzReadCurrentFile(): la
   minizip antigua limita la lectura al tamano sin comprimir declarado
   y da CRC erroneo en ZIPs que otros programas abren sin problema.
   Aqui el deflate se infla hasta el final del stream y se comprueba
   con nuestro propio CRC-32. */
static int zip_extract_all(const char *zip_path, const char *dst,
                           ZipProgress *prog, char *reason, size_t reason_cap)
{
    static char buf[ZIP_BUF_SIZE];     /* datos descomprimidos */
    static char raw[ZIP_BUF_SIZE];     /* datos comprimidos */
    static unsigned char ch[46];
    char entry[MAX_PATH], rel[MAX_PATH], desired[MAX_PATH];
    char parent[MAX_PATH], outpath[MAX_PATH];
    unsigned char eocd[22], lh[30];
    FILE *fz, *f;
    unzFile uz;
    long cd_off, cd_pos = 0, nentries, i;
    unsigned long long total = 0;
    unsigned done = 0, extracted = 0;
    int err = 0;

    if (reason && reason_cap)
        reason[0] = '\0';
#define ZIP_REASON(text) do { if (reason && reason_cap) \
        snprintf(reason, reason_cap, "%s", text); } while (0)

    fz = fopen(zip_path, "rb");
    if (!fz) {
        ZIP_REASON("no se pudo abrir el archivo ZIP");
        return -1;
    }
    if (zip_find_eocd(fz, eocd) < 0) {
        ZIP_REASON("no se pudo leer el indice del ZIP");
        fclose(fz);
        return -1;
    }
    nentries = zip_le16(eocd + 10);
    cd_off = (long)zip_le32(eocd + 16);
    if (nentries == 0xffff) {
        ZIP_REASON("ZIP64 no soportado en la 3DS");
        fclose(fz);
        return -1;
    }

    if (prog) {
        long p = 0;

        /* Primer paso: contamos las entradas para tener un total real. */
        prog->total = 0;
        for (i = 0; i < nentries; ++i) {
            if (!zip_central_at(fz, cd_off, &p, ch, entry, sizeof(entry)))
                break;
            if (zip_safe_relpath(rel, sizeof(rel), entry))
                prog->total += 100;
        }
        zip_report(prog, "Extrayendo ZIP...", 0, prog->total, true);
    }

    /* minizip solo se usa para leer los bytes comprimidos en modo raw;
       asi evitamos depender de nuestros propios fseek/fread sobre la SD. */
    uz = unzOpen(zip_path);
    if (!uz) {
        ZIP_REASON("no se pudo abrir el archivo ZIP");
        fclose(fz);
        return -1;
    }

    for (i = 0; i < nentries; ++i) {
        u16 flags, method, nl, el;
        u32 crc_exp, crc_local, comp_size, uncomp_size, ext_attr, local_off;
        long data_off, consumed = 0;
        unsigned long long written = 0;
        u32 file_crc = 0xFFFFFFFFu;
        bool is_dir, bad = false, cancelled = false;

        if (!zip_central_at(fz, cd_off, &cd_pos, ch, entry, sizeof(entry))) {
            ZIP_REASON("indice del ZIP danado");
            err = 1;
            break;
        }
        if ((i == 0 ? unzGoToFirstFile(uz) : unzGoToNextFile(uz)) != UNZ_OK) {
            ZIP_REASON("indice del ZIP danado");
            err = 1;
            break;
        }
        if (!zip_safe_relpath(rel, sizeof(rel), entry))
            continue;
        if (op_cancelled()) {
            ZIP_REASON("cancelado");
            err = 1;
            break;
        }

        flags = zip_le16(ch + 8);
        method = zip_le16(ch + 10);
        crc_exp = zip_le32(ch + 16);
        comp_size = zip_le32(ch + 20);
        uncomp_size = zip_le32(ch + 24);
        ext_attr = zip_le32(ch + 38);
        local_off = zip_le32(ch + 42);
        is_dir = rel[strlen(rel) - 1] == '/' ||
                 (ext_attr & 0x10u) != 0 ||
                 ((ext_attr >> 16) & 0xF000u) == 0x4000u;

        if (is_dir) {
            size_t len = strlen(rel);

            if (len && rel[len - 1] == '/')
                rel[len - 1] = '\0';
            if (!rel[0] || !join_path(desired, sizeof(desired), dst, rel) ||
                !ensure_dir(desired)) {
                ZIP_REASON("no se pudo crear una carpeta en la SD");
                err = 1;
                break;
            }
            done++;
            if (prog)
                zip_report(prog, rel, done * 100, prog->total, false);
            continue;
        }
        if (flags & 1u) {
            ZIP_REASON("el ZIP esta cifrado; quita la contrasena");
            err = 1;
            break;
        }
        if (method != 0 && method != 8) {
            ZIP_REASON("metodo de compresion no soportado; usa deflate");
            err = 1;
            break;
        }
        if (comp_size == 0xffffffffu || uncomp_size == 0xffffffffu ||
            local_off == 0xffffffffu) {
            ZIP_REASON("ZIP64 no soportado en la 3DS");
            err = 1;
            break;
        }
        if (done >= MAX_ZIP_ENTRIES || total > MAX_ZIP_TOTAL) {
            ZIP_REASON("el ZIP supera el limite de 2000 elementos o 2 GB");
            err = 1;
            break;
        }
        if (fseek(fz, (long)local_off, SEEK_SET) != 0 ||
            fread(lh, 1, 30, fz) != 30 ||
            zip_le32(lh) != 0x04034b50u) {
            ZIP_REASON("cabecera local del ZIP danada");
            err = 1;
            break;
        }
        crc_local = zip_le32(lh + 14);
        nl = zip_le16(lh + 26);
        el = zip_le16(lh + 28);
        data_off = (long)local_off + 30 + nl + el;

        if (!join_path(desired, sizeof(desired), dst, rel)) {
            ZIP_REASON("ruta demasiado larga");
            err = 1;
            break;
        }
        path_parent(parent, sizeof(parent), desired);
        if (!ensure_dir(parent)) {
            ZIP_REASON("no se pudo crear una carpeta en la SD");
            err = 1;
            break;
        }
        make_unique_path(outpath, sizeof(outpath), parent,
                         path_basename(desired));

        f = fopen(outpath, "wb");
        if (!f) {
            ZIP_REASON("no se pudo crear el archivo en la SD");
            err = 1;
            break;
        }

        if (method == 0) {
            while (consumed < (long)comp_size) {
                size_t want = sizeof(buf), r;
                u64 est = uncomp_size ? uncomp_size : (written ? written : 1);
                unsigned step;

                if ((unsigned long)(comp_size - (unsigned long)consumed) < want)
                    want = (size_t)(comp_size - (unsigned long)consumed);
                if (op_cancelled()) {
                    ZIP_REASON("cancelado");
                    cancelled = true; bad = true; break;
                }
                if (fseek(fz, data_off + consumed, SEEK_SET) != 0 ||
                    (r = fread(buf, 1, want, fz)) == 0) {
                    ZIP_REASON("datos del ZIP incompletos");
                    bad = true; break;
                }
                consumed += (long)r;
                if (total + r > MAX_ZIP_TOTAL) {
                    ZIP_REASON("el ZIP supera el limite de 2 GB");
                    bad = true; break;
                }
                if (fwrite(buf, 1, r, f) != r) {
                    ZIP_REASON("no se pudo escribir en la SD (espacio insuficiente)");
                    bad = true; break;
                }
                total += r;
                written += r;
                file_crc = crc32_update(file_crc, buf, r);
                step = (unsigned)(written * 100ULL / est);
                if (step > 100)
                    step = 100;
                if (prog)
                    zip_report(prog, path_basename(desired),
                               done * 100 + step, prog->total, false);
            }
        } else {
            z_stream strm;
            int zr, stall = 0, mm, ll;
            bool raw_open = false, strm_ok = false, input_eof = false;

            /* Pedimos a minizip los bytes comprimidos en modo raw. Asi la
               posicion de los datos la calcula la misma libreria que leyó
               el directorio central, sin nuestros propios fseek/fread. */
            if (unzOpenCurrentFile3(uz, &mm, &ll, 1, NULL) != UNZ_OK) {
                ZIP_REASON("no se pudo abrir la entrada del ZIP (cifrada o danada)");
                bad = true;
            } else {
                raw_open = true;
                memset(&strm, 0, sizeof(strm));
                if (inflateInit2(&strm, -MAX_WBITS) != Z_OK) {
                    ZIP_REASON("no se pudo inicializar la descompresion");
                    bad = true;
                } else {
                    strm_ok = true;
                }
            }
            while (!bad) {
                size_t produced, nr = 0;
                u64 est = uncomp_size ? uncomp_size : (written ? written : 1);
                unsigned step;

                if (strm.avail_in == 0 && !input_eof) {
                    int rr;

                    if (op_cancelled()) {
                        ZIP_REASON("cancelado");
                        cancelled = true; bad = true; break;
                    }
                    rr = unzReadCurrentFile(uz, raw, (unsigned)sizeof(raw));
                    if (rr < 0) {
                        ZIP_REASON("datos del ZIP danados al leer");
                        bad = true; break;
                    }
                    if (rr == 0) {
                        input_eof = true;
                    } else {
                        nr = (size_t)rr;
                        strm.next_in = (Bytef *)raw;
                        strm.avail_in = (uInt)nr;
                    }
                }
                strm.next_out = (Bytef *)buf;
                strm.avail_out = (uInt)sizeof(buf);
                zr = inflate(&strm, Z_NO_FLUSH);
                produced = sizeof(buf) - strm.avail_out;
                if (produced) {
                    if (op_cancelled()) {
                        ZIP_REASON("cancelado");
                        cancelled = true; bad = true; break;
                    }
                    if (total + produced > MAX_ZIP_TOTAL) {
                        ZIP_REASON("el ZIP supera el limite de 2 GB");
                        bad = true; break;
                    }
                    if (fwrite(buf, 1, produced, f) != produced) {
                        ZIP_REASON("no se pudo escribir en la SD (espacio insuficiente)");
                        bad = true; break;
                    }
                    total += produced;
                    written += produced;
                    file_crc = crc32_update(file_crc, buf, produced);
                    step = (unsigned)(written * 100ULL / est);
                    if (step > 100)
                        step = 100;
                    if (prog)
                        zip_report(prog, path_basename(desired),
                                   done * 100 + step, prog->total, false);
                }
                if (zr == Z_STREAM_END)
                    break;
                if (zr != Z_OK && zr != Z_BUF_ERROR) {
                    /* Si ya salieron todos los bytes y el CRC cuadra, un
                       Z_DATA_ERROR al cerrar el stream raw es inofensivo. */
                    if (zr == Z_DATA_ERROR && uncomp_size &&
                        written >= uncomp_size)
                        break;
                    if (reason && reason_cap)
                        snprintf(reason, reason_cap,
                                 "datos del ZIP danados (%d: %s @%lu)",
                                 zr, strm.msg ? strm.msg : "?",
                                 (unsigned long)strm.total_in);
                    bad = true;
                    break;
                }
                if (produced == 0 && nr == 0 && ++stall >= 2) {
                    if (uncomp_size && written >= uncomp_size)
                        break;   /* hay ZIPs que omiten el bloque final */
                    ZIP_REASON("datos del ZIP incompletos");
                    bad = true;
                    break;
                }
                if (produced || nr)
                    stall = 0;
            }
            if (strm_ok)
                inflateEnd(&strm);
            if (raw_open)
                unzCloseCurrentFile(uz);
        }

        if (fclose(f) != 0 && !bad) {
            ZIP_REASON("no se pudo cerrar el archivo en la SD");
            bad = true;
        }
        if (!bad && !cancelled) {
            u32 crc_desc = 0;
            bool has_desc = false;

            file_crc ^= 0xFFFFFFFFu;
            /* Aceptamos el CRC del central, el de la cabecera local o el
               del data descriptor: algunos ZIPs solo rellenan uno. */
            if ((flags & 8u) || crc_exp == 0) {
                unsigned char dd[16];
                size_t dn;

                if (fseek(fz, data_off + (long)comp_size, SEEK_SET) == 0 &&
                    (dn = fread(dd, 1, sizeof(dd), fz)) >= 4) {
                    crc_desc = (zip_le32(dd) == 0x08074b50u && dn >= 8)
                               ? zip_le32(dd + 4) : zip_le32(dd);
                    has_desc = true;
                }
            }
            if (file_crc != crc_exp && file_crc != crc_local &&
                !(has_desc && file_crc == crc_desc)) {
                if (reason && reason_cap)
                    snprintf(reason, reason_cap, "CRC incorrecto en %s",
                             path_basename(desired));
                bad = true;
            }
        }
        if (bad) {
            remove(outpath);
            err = 1;
            break;
        }
        extracted++;
        done++;
        if (prog)
            zip_report(prog, path_basename(desired), done * 100,
                       prog->total, false);
    }

    unzClose(uz);
    fclose(fz);
#undef ZIP_REASON
    return err ? -1 : (int)extracted;
}

/* POST /api/zip:
     op=pack&src=/a&src=/b&dst=/3ds&name=copia.zip
     op=unpack&src=/3ds/copia.zip&dst=/3ds

   Se ejecuta en un hilo con pila grande: minizip's zipOpen3() reserva
   64 KB de pila y con la pila por defecto del 3dsx se producia un data
   abort al comprimir (crash_dump con FAR justo debajo de SP). */
static void zip_job_run(Server *srv, int fd, const char *body, size_t len)
{
    char op[16], raw[MAX_PATH], dst[MAX_PATH], name[MAX_NAME];
    char srcs[MAX_OP_SOURCES][MAX_PATH];
    char final[MAX_PATH], tmp[MAX_PATH], tmp_name[MAX_NAME], msg[1024];
    char progress[96], reason[160];
    char source_label[MAX_NAME + 32];
    struct stat st;
    ZipProgress prog;
    int i, n = 0, files = 0;
    bool packing;

    msg[0] = '\0';
    if (!form_value(body, len, "op", 0, op, sizeof(op))) {
        send_json_msg(fd, "400 Bad Request", false, "Falta la operacion.");
        return;
    }
    packing = !strcmp(op, "pack");
    if (!packing && strcmp(op, "unpack")) {
        send_json_msg(fd, "400 Bad Request", false, "Operacion ZIP desconocida.");
        return;
    }
    if (!form_value(body, len, "dst", 0, raw, sizeof(raw)) ||
        !normalize_path(dst, sizeof(dst), raw) ||
        stat(dst, &st) != 0 || !S_ISDIR(st.st_mode)) {
        send_json_msg(fd, "400 Bad Request", false,
                      "La carpeta destino no existe.");
        return;
    }
    for (i = 0; i < MAX_OP_SOURCES; ++i) {
        if (!form_value(body, len, "src", i, raw, sizeof(raw)))
            break;
        if (!normalize_path(srcs[n], sizeof(srcs[0]), raw) ||
            !strcmp(srcs[n], "/"))
            continue;
        n++;
    }
    if (n == 0) {
        send_json_msg(fd, "400 Bad Request", false,
                      "No se indicaron archivos.");
        return;
    }

    memset(&prog, 0, sizeof(prog));
    prog.srv = srv;
    prog.fd = fd;
    reason[0] = '\0';
    sources_label(source_label, sizeof(source_label), srcs, n);

    if (packing) {
        zipFile zf;
        u64 done = 0;

        if (!form_value(body, len, "name", 0, name, sizeof(name)) || !name[0]) {
            send_json_msg(fd, "400 Bad Request", false,
                          "Escribe un nombre para el ZIP.");
            return;
        }
        sanitize_name(name);
        zip_ensure_extension(name, sizeof(name));
        if (!name[0]) {
            send_json_msg(fd, "400 Bad Request", false,
                          "Nombre no valido.");
            return;
        }
        make_unique_path(final, sizeof(final), dst, name);
        snprintf(tmp_name, sizeof(tmp_name), ".%.245s.tmp", name);
        make_unique_path(tmp, sizeof(tmp), dst, tmp_name);

        /* El total real son bytes de los archivos (y entradas de carpeta),
           no solo elementos: asi se ve avance dentro de un archivo grande. */
        for (i = 0; i < n; ++i)
            prog.total += zip_plan_tree(srcs[i], tmp, 0);
        if (prog.total == 0)
            prog.total = (u64)n;

        send_chunked_start(fd);
        zip_report(&prog, "Creando ZIP...", 0, prog.total, true);

        zf = zipOpen(tmp, 0);
        if (!zf) {
            if (g_cancel)
                snprintf(msg, sizeof(msg), "#%s> cancelado", source_label);
            else
                snprintf(msg, sizeof(msg),
                         "#%s> error: no se pudo crear el ZIP", source_label);
            set_error_notice(srv->state, "%s", msg);
            send_zip_line(fd, false, NULL, msg, -1);
            send_chunk_end(fd);
            return;
        }
        for (i = 0; i < n; ++i) {
            if (stat(srcs[i], &st) != 0) {
                files = -1;
                break;
            }
            snprintf(progress, sizeof(progress), "Comprimiendo %d/%d...",
                     i + 1, n);
            zip_report(&prog, progress, done, prog.total, false);
            if (!zip_add_tree(zf, srcs[i], path_basename(srcs[i]), tmp, 0,
                              &prog, &done)) {
                files = -1;
                break;
            }
            files++;
        }
        if (zipClose(zf, NULL) != ZIP_OK)
            files = -1;
        if (files >= 0 && rename_path(tmp, final)) {
            zip_report(&prog, "Creado", prog.total, prog.total, true);
            snprintf(msg, sizeof(msg), "#%s> %s (%d elemento(s))",
                     source_label, path_basename(final), files);
            set_notice(srv->state, "%s", msg);
            send_zip_line(fd, true, NULL, msg, -1);
        } else {
            remove(tmp);   /* nunca queda el .tmp a medias */
            if (g_cancel)
                snprintf(msg, sizeof(msg), "#%s> cancelado", source_label);
            else
                snprintf(msg, sizeof(msg),
                         "#%s> error: no se pudo terminar el ZIP", source_label);
            set_error_notice(srv->state, "%s", msg);
            send_zip_line(fd, false, NULL, msg, -1);
            send_chunk_end(fd);
            return;
        }
    } else {
        if (n != 1) {
            send_json_msg(fd, "400 Bad Request", false,
                          "Selecciona un solo ZIP para extraer.");
            return;
        }
        if (stat(srcs[0], &st) != 0 || S_ISDIR(st.st_mode)) {
            send_json_msg(fd, "400 Bad Request", false,
                          "La ruta no es un archivo ZIP.");
            return;
        }
        send_chunked_start(fd);
        files = zip_extract_all(srcs[0], dst, &prog, reason, sizeof(reason));
        if (files < 0) {
            if (g_cancel)
                snprintf(msg, sizeof(msg), "#%s> cancelado", source_label);
            else
                snprintf(msg, sizeof(msg), "#%s> error al extraer: %s",
                         source_label, reason[0] ? reason : "no se pudo extraer");
            set_error_notice(srv->state, "%s", msg);
            send_zip_line(fd, false, NULL, msg, -1);
            send_chunk_end(fd);
            return;
        }
        zip_report(&prog, "Extraido", prog.total, prog.total, true);
        snprintf(msg, sizeof(msg), "#%s> extraido en %s (%d archivo(s))",
                 source_label, dst, files);
        set_notice(srv->state, "%s", msg);
        send_zip_line(fd, true, NULL, msg, -1);
    }

    send_chunk_end(fd);
}

/* 192 KB de pila: zipOpen3() usa 64 KB y las rutas recursivas suman varios
   KB mas. El servidor esta monohilo, asi que solo hay un trabajo a la vez. */
#define ZIP_THREAD_STACK (192 * 1024)

typedef struct {
    Server     *srv;
    int         fd;
    const char *body;
    size_t      len;
} ZipJob;

static void zip_thread_entry(void *arg)
{
    ZipJob *job = (ZipJob *)arg;

    zip_job_run(job->srv, job->fd, job->body, job->len);
}

static void handle_api_zip(Server *srv, int fd, const char *body, size_t len)
{
    static ZipJob job;
    Thread t;

    job.srv = srv;
    job.fd = fd;
    job.body = body;
    job.len = len;

    op_begin();
    t = threadCreate(zip_thread_entry, &job, ZIP_THREAD_STACK, 0x20, 0, false);
    if (!t) {
        send_json_msg(fd, "500 Internal Server Error", false,
                      "No se pudo iniciar la operacion ZIP.");
        op_end();
        return;
    }
    /* El cuerpo apunta a ClientSlot.hdr: debe seguir vivo mientras el hilo
       trabaja, por eso esperamos aqui antes de seguir recibiendo clientes. */
    threadJoin(t, U64_MAX);
    threadFree(t);
    op_end();
}

/* POST /api/op con cuerpo:
     op=mkdir&path=/3ds&name=Carpeta
     op=rename&src=/3ds/a&dst=/3ds&name=b
     op=delete&src=/a&src=/b
     op=copy|move&src=/a&src=/b&dst=/3ds/Recibe               */
static void handle_api_op_inner(Server *srv, int fd, const char *body, size_t len)
{
    char op[32], raw[MAX_PATH], path[MAX_PATH];
    char dst_raw[MAX_PATH], dst[MAX_PATH], name[MAX_NAME];
    /* 16 rutas de 512 bytes por tabla: si esto fuera local, el marco de la
       funcion superaba los 28 KB y desbordaba la pila al renombrar. El
       servidor es monohilo, asi que se comparten con seguridad. */
    static char srcs[MAX_OP_SOURCES][MAX_PATH];
    static char moved_from[MAX_OP_SOURCES][MAX_PATH];
    static char moved_to[MAX_OP_SOURCES][MAX_PATH];
    char msg[1024];
    char source_label[MAX_NAME + 32];
    struct stat st;
    int i, n = 0, done = 0, moved_count = 0;
    bool failed_any = false;

    msg[0] = '\0';
    if (!form_value(body, len, "op", 0, op, sizeof(op))) {
        send_json_msg(fd, "400 Bad Request", false, "Falta la operacion.");
        return;
    }

    if (!strcmp(op, "mkdir")) {
        char parent[MAX_PATH], target[MAX_PATH];

        draw_operation(srv, "Creando carpeta...");
        if (!form_value(body, len, "path", 0, raw, sizeof(raw)) ||
            !normalize_path(path, sizeof(path), raw) ||
            !form_value(body, len, "name", 0, name, sizeof(name)) ||
            !name[0] || strchr(name, '/') || strchr(name, '\\') ||
            !strcmp(name, ".") || !strcmp(name, "..")) {
            send_json_msg(fd, "400 Bad Request", false, "Nombre no valido.");
            return;
        }
        path_parent(parent, sizeof(parent), path);
        ensure_dir(parent);
        if (!join_path(target, sizeof(target), path, name)) {
            send_json_msg(fd, "400 Bad Request", false, "Ruta demasiado larga.");
            return;
        }
        if (op_cancelled()) {
            snprintf(msg, sizeof(msg), "#%s> cancelado", name);
            set_error_notice(srv->state, "%s", msg);
            send_json_msg(fd, "400 Bad Request", false, msg);
            return;
        }
        if (stat(target, &st) == 0 || mkdir(target, 0777) != 0) {
            snprintf(msg, sizeof(msg), "#%s> error al crear la carpeta", name);
            set_error_notice(srv->state, "%s", msg);
            send_json_msg(fd, "400 Bad Request", false, msg);
            return;
        }
        snprintf(msg, sizeof(msg), "#%s> carpeta creada", name);
        set_notice(srv->state, "%s", msg);
    } else if (!strcmp(op, "rename")) {
        char target[MAX_PATH];

        draw_operation(srv, "Renombrando...");
        if (!form_value(body, len, "src", 0, raw, sizeof(raw)) ||
            !normalize_path(path, sizeof(path), raw) ||
            !strcmp(path, "/") ||
            !form_value(body, len, "dst", 0, dst_raw, sizeof(dst_raw)) ||
            !normalize_path(dst, sizeof(dst), dst_raw) ||
            !form_value(body, len, "name", 0, name, sizeof(name)) ||
            !name[0] || strchr(name, '/') || strchr(name, '\\') ||
            !strcmp(name, ".") || !strcmp(name, "..")) {
            send_json_msg(fd, "400 Bad Request", false, "Rutas no validas.");
            return;
        }
        if (!join_path(target, sizeof(target), dst, name)) {
            send_json_msg(fd, "400 Bad Request", false, "Ruta demasiado larga.");
            return;
        }
        if (op_cancelled()) {
            snprintf(msg, sizeof(msg), "#%s> cancelado", path_basename(path));
            set_error_notice(srv->state, "%s", msg);
            send_json_msg(fd, "400 Bad Request", false, msg);
            return;
        }
        if (!strcmp(path, target) ||
            (stat(path, &st) == 0 && S_ISDIR(st.st_mode) &&
             path_is_inside(target, path)) ||
            stat(target, &st) == 0 || !rename_path(path, target)) {
            snprintf(msg, sizeof(msg), "#%s> error al renombrar",
                     path_basename(path));
            set_error_notice(srv->state, "%s", msg);
            send_json_msg(fd, "400 Bad Request", false, msg);
            return;
        }
        snprintf(msg, sizeof(msg), "#%s> renombrado a %s",
                 path_basename(path), name);
        set_notice(srv->state, "%s", msg);
    } else if (!strcmp(op, "delete")) {
        draw_operation(srv, "Borrando...");
        for (i = 0; i < MAX_OP_SOURCES; ++i) {
            if (!form_value(body, len, "src", i, raw, sizeof(raw)))
                break;
            if (!normalize_path(srcs[n], sizeof(srcs[0]), raw) ||
                !strcmp(srcs[n], "/"))
                continue;
            n++;
        }
        sources_label(source_label, sizeof(source_label), srcs, n);
        for (i = 0; i < n; ++i) {
            if (op_cancelled())
                break;
            if (remove_path(srcs[i]))
                done++;
            else
                failed_any = true;
        }
        if (g_cancel) {
            snprintf(msg, sizeof(msg), "#%s> cancelado", source_label);
            set_error_notice(srv->state, "%s", msg);
            send_json_msg(fd, "400 Bad Request", false, msg);
            return;
        }
        if (n == 0 || failed_any) {
            snprintf(msg, sizeof(msg), "#%s> error al borrar", source_label);
            set_error_notice(srv->state, "%s", msg);
            send_json_msg(fd, "400 Bad Request", false, msg);
            return;
        }
        snprintf(msg, sizeof(msg), "#%s> borrados %d elemento(s)",
                 source_label, done);
        set_notice(srv->state, "%s", msg);
    } else if (!strcmp(op, "copy") || !strcmp(op, "move")) {
        bool moving = !strcmp(op, "move");

        draw_operation(srv, moving ? "Moviendo..." : "Copiando...");
        if (!form_value(body, len, "dst", 0, dst_raw, sizeof(dst_raw)) ||
            !normalize_path(dst, sizeof(dst), dst_raw)) {
            send_json_msg(fd, "400 Bad Request", false,
                          "Carpeta destino no valida.");
            return;
        }
        for (i = 0; i < MAX_OP_SOURCES; ++i) {
            if (!form_value(body, len, "src", i, raw, sizeof(raw)))
                break;
            if (!normalize_path(srcs[n], sizeof(srcs[0]), raw) ||
                !strcmp(srcs[n], "/"))
                continue;
            n++;
        }
        sources_label(source_label, sizeof(source_label), srcs, n);
        if (n == 0) {
            send_json_msg(fd, "400 Bad Request", false,
                          "No se indicaron archivos.");
            return;
        }
        ensure_dir(dst);
        if (stat(dst, &st) != 0 || !S_ISDIR(st.st_mode)) {
            send_json_msg(fd, "400 Bad Request", false,
                          "La carpeta destino no existe.");
            return;
        }
        for (i = 0; i < n; ++i) {
            bool item_ok;

            if (op_cancelled())
                break;
            if (stat(srcs[i], &st) == 0 && S_ISDIR(st.st_mode) &&
                path_is_inside(dst, srcs[i])) {
                failed_any = true;
                continue;
            }
            if (moving) {
                char target[MAX_PATH];

                snprintf(name, sizeof(name), "%.255s", path_basename(srcs[i]));
                make_unique_path(target, sizeof(target), dst, name);
                item_ok = rename_path(srcs[i], target);
                if (item_ok && moved_count < MAX_OP_SOURCES) {
                    snprintf(moved_from[moved_count], MAX_PATH, "%.*s",
                             MAX_PATH - 1, srcs[i]);
                    snprintf(moved_to[moved_count], MAX_PATH, "%.*s",
                             MAX_PATH - 1, target);
                    moved_count++;
                }
            } else {
                item_ok = copy_path(srcs[i], dst, 0);
            }
            if (item_ok)
                done++;
            else
                failed_any = true;
        }
        if (g_cancel) {
            /* Devolvemos los elementos ya movidos y copy_path borra sus
               parciales: asi se recupera el estado anterior al cancelar. */
            for (i = moved_count - 1; i >= 0; --i)
                rename_path(moved_to[i], moved_from[i]);
            snprintf(msg, sizeof(msg), "#%s> cancelado", source_label);
            set_error_notice(srv->state, "%s", msg);
            send_json_msg(fd, "400 Bad Request", false, msg);
            return;
        }
        if (failed_any) {
            snprintf(msg, sizeof(msg),
                     "#%s> error: terminaron %d de %d elemento(s)",
                     source_label, done, n);
            set_error_notice(srv->state, "%s", msg);
            send_json_msg(fd, "400 Bad Request", false, msg);
            return;
        }
        snprintf(msg, sizeof(msg), "#%s> %s %d elemento(s) en %s",
                 source_label, moving ? "movidos" : "copiados", done, dst);
        set_notice(srv->state, "%s", msg);
    } else {
        send_json_msg(fd, "400 Bad Request", false, "Operacion desconocida.");
        return;
    }

    send_json_msg(fd, "200 OK", true, msg);
}

/* Fija la pantalla de progreso durante toda la operacion, incluso en los
   retornos anticipados por validacion. */
static void handle_api_op(Server *srv, int fd, const char *body, size_t len)
{
    op_begin();
    handle_api_op_inner(srv, fd, body, len);
    op_end();
}

static void send_index(int fd)
{
    /* Leemos el fichero sin fseek/ftell: algunos montajes romfs no informan
       bien del tamano y eso deja Content-Length: 0 (pagina en blanco). */
    static char buf[65536];
    const char *body = INDEX_HTML;
    size_t body_len = INDEX_HTML_LEN;
    FILE *f = fopen("romfs:/index.html", "rb");
    char hdr[256];
    size_t total = 0;
    int n;

    if (f) {
        size_t r;
        while (total < sizeof(buf) - 1 &&
               (r = fread(buf + total, 1, sizeof(buf) - 1 - total, f)) > 0) {
            total += r;
        }
        fclose(f);
        if (total > 0) {
            buf[total] = '\0';
            body = buf;
            body_len = total;
        }
    }

    n = snprintf(hdr, sizeof(hdr),
                 "HTTP/1.0 200 OK\r\n"
                 "Content-Type: text/html; charset=utf-8\r\n"
                 "Content-Length: %lu\r\n"
                 "Connection: close\r\n"
                 "Cache-Control: no-store\r\n\r\n",
                 (unsigned long)body_len);
    if (n > 0)
        send_all(fd, hdr, strlen(hdr));

    /* SOCU solo acepta bloques pequenos en un send(): partimos la pagina. */
    for (size_t off = 0; off < body_len; ) {
        size_t chunk = body_len - off;
        if (chunk > 4096)
            chunk = 4096;
        if (send_all(fd, body + off, chunk) < 0)
            break;
        off += chunk;
    }
}

static void handle_upload(Server *srv, int fd, const char *hdr, size_t hdr_len,
                          const char *body0, size_t body0_len)
{
    const char *cl = find_header(hdr, hdr_len, "Content-Length");
    const char *fn;
    const char *crch;
    const char *expect;
    const char *folder;
    char *endp = NULL;
    u32 expected_crc, crc;
    unsigned long long total;
    char raw[MAX_NAME];
    char dest[MAX_PATH];
    char full[MAX_PATH];
    char msg[512];
    char err[128] = "";
    Handle out = 0;
    uint16_t upath[MAX_PATH];
    ssize_t ulen;
    FS_Path fspath;
    Result fres;
    static char buf[RECV_CHUNK];
    static WriteQueue wq;
    unsigned long long done = 0;
    bool ok = true, cancelled = false;
    u64 last_draw = 0, speed_time = 0;
    unsigned long long speed_done = 0, speed = 0;
    socklen_t optlen;

    optlen = sizeof(srv->state->diag_rcvbuf);
    if (getsockopt(fd, SOL_SOCKET, SO_RCVBUF,
                   &srv->state->diag_rcvbuf, &optlen) != 0)
        srv->state->diag_rcvbuf = -1;

    if (!cl) {
        send_simple(fd, "400 Bad Request", "Falta Content-Length.");
        return;
    }

    total = strtoull(cl, &endp, 10);
    while (*endp == ' ')
        endp++;
    if (*endp != '\0' || (total == 0 && cl[0] != '0')) {
        send_simple(fd, "400 Bad Request", "Content-Length no valido.");
        return;
    }
    if (total > MAX_BODY) {
        send_simple(fd, "413 Payload Too Large",
                    "El archivo supera el limite de la SD (4 GB).");
        return;
    }

    fn = find_header(hdr, hdr_len, "X-File-Name");
    if (!fn || !*fn) {
        send_simple(fd, "400 Bad Request", "Falta el nombre del archivo.");
        return;
    }
    url_decode(raw, sizeof(raw), fn);
    sanitize_name(raw);

    crch = find_header(hdr, hdr_len, "X-File-CRC");
    if (!crch || strlen(crch) != 8) {
        send_simple(fd, "400 Bad Request", "Falta el CRC del archivo.");
        return;
    }
    expected_crc = (u32)strtoul(crch, &endp, 16);
    while (*endp == ' ')
        endp++;
    if (*endp != '\0') {
        send_simple(fd, "400 Bad Request", "CRC no valido.");
        return;
    }

    expect = find_header(hdr, hdr_len, "Expect");
    if (expect && !strncasecmp(expect, "100-continue", 12))
        send_all(fd, "HTTP/1.1 100 Continue\r\n\r\n",
                 sizeof("HTTP/1.1 100 Continue\r\n\r\n") - 1);

    /* El navegador envia la carpeta abierta en el explorador. Si no viene
       (clientes antiguos), se mantiene la elegida en la consola. */
    folder = find_header(hdr, hdr_len, "X-Upload-Path");
    if (folder && *folder) {
        char raw_dir[MAX_PATH];
        struct stat dst;

        url_decode(raw_dir, sizeof(raw_dir), folder);
        if (!normalize_path(dest, sizeof(dest), raw_dir) ||
            stat(dest, &dst) != 0 || !S_ISDIR(dst.st_mode)) {
            send_simple(fd, "400 Bad Request",
                        "La carpeta seleccionada en el navegador no existe.");
            return;
        }
        snprintf(srv->state->dest, sizeof(srv->state->dest), "%s", dest);
    } else {
        snprintf(dest, sizeof(dest), "%s", srv->state->dest);
    }

    if (strlen(dest) + strlen(raw) + 2 >= sizeof(full)) {
        send_simple(fd, "500 Internal Server Error", "Ruta destino demasiado larga.");
        return;
    }
    make_unique_path(full, sizeof(full), dest, raw);

    /* Igual que 3hs: ruta UTF-16, FSUSER_OpenFileDirectly y tamano final
       reservado con FSFILE_SetSize antes de escribir el primer byte. */
    ulen = utf8_to_utf16(upath, (const uint8_t *)full, strlen(full));
    if (ulen < 0 || (size_t)ulen >= MAX_PATH - 1) {
        send_simple(fd, "500 Internal Server Error",
                    "Ruta destino no valida para la SD.");
        set_error_notice(srv->state, "#%s> ruta destino no valida", raw);
        return;
    }
    upath[ulen] = 0;
    fspath = fsMakePath(PATH_UTF16, upath);
    remove(full);               /* el servicio FS no trunca al abrir */
    fres = FSUSER_OpenFileDirectly(&out, ARCHIVE_SDMC,
                                   fsMakePath(PATH_EMPTY, ""), fspath,
                                   FS_OPEN_CREATE | FS_OPEN_WRITE, 0);
    if (R_FAILED(fres)) {
        snprintf(msg, sizeof(msg), "No se pudo crear el archivo: %08lX",
                 (unsigned long)fres);
        send_simple(fd, "500 Internal Server Error", msg);
        set_error_notice(srv->state, "#%s> error: no se pudo crear el archivo",
                         raw);
        return;
    }
    fres = FSFILE_SetSize(out, total);
    if (R_FAILED(fres)) {
        FSFILE_Close(out);
        snprintf(msg, sizeof(msg), "No se pudo reservar el archivo: %08lX",
                 (unsigned long)fres);
        send_simple(fd, "500 Internal Server Error", msg);
        set_error_notice(srv->state, "#%s> error: no se pudo reservar el archivo",
                         raw);
        return;
    }

    srv->transferring = true;
    op_begin();
    srv->transfer_start = osGetTime();
    srv->state->crc_ok = false;
    srv->state->crc_failed = false;
    srv->state->last_crc = 0;
    crc = 0xFFFFFFFFu;
    srv->state->diag_recv_ms = 0;
    srv->state->diag_write_ms = 0;
    srv->state->diag_calls = 0;
    srv->state->diag_write_calls = 0;
    srv->state->diag_written = 0;
    wq_init(&wq, srv->state, out);
    speed_time = srv->transfer_start;
    speed_done = 0;
    snprintf(srv->state->last_name, sizeof(srv->state->last_name), "%s", raw);
    srv->state->last_size = total;
    srv->state->have_last = true;
    draw_transfer(srv, raw, 0, total, 0);
    present_frame();

    /* El navegador suele enviar parte del archivo en el mismo paquete que
       las cabeceras. Antes se descartaba y la subida se quedaba cortada. */
    if (body0_len > total)
        body0_len = (size_t)total;
    if (body0_len > 0) {
        crc = crc32_update(crc, body0, body0_len);
        if (!wq_write(&wq, body0, body0_len, err, sizeof(err))) {
            ok = false;
        } else {
            done += (unsigned long long)body0_len;
            draw_transfer(srv, raw, done, total, 0);
            present_frame();
            last_draw = osGetTime();
        }
    }

    while (done < total && ok) {
        size_t want = sizeof(buf);
        int n;

        hidScanInput();
        if ((hidKeysDown() & KEY_B) || (hidKeysHeld() & KEY_START)) {
            cancelled = true;
            if (hidKeysHeld() & KEY_START)
                g_quit = true;   /* START siempre significa salir */
            break;
        }

        if (total - done < (unsigned long long)want)
            want = (size_t)(total - done);

        /* Camino rapido: un solo recv por bloque. select() solo si no hay
           datos, para poder seguir leyendo START sin penalizar la velocidad. */
        {
            u64 t0 = osGetTime();
            n = recv(fd, buf, want, MSG_DONTWAIT);
            if (n < 0 && (errno == EAGAIN || errno == EWOULDBLOCK)) {
                int r = wait_readable(fd, 100);
                if (r == 0) {
                    srv->state->diag_recv_ms += osGetTime() - t0;
                    continue;
                }
                if (r < 0) {
                    if (errno == EINTR)
                        continue;
                    snprintf(err, sizeof(err), "Error de red al recibir");
                    ok = false;
                    break;
                }
                n = recv(fd, buf, want, 0);
            }
            srv->state->diag_recv_ms += osGetTime() - t0;
            srv->state->diag_calls++;
        }
        if (n < 0) {
            if (errno == EINTR)
                continue;
            snprintf(err, sizeof(err), "Error de red al recibir");
            ok = false;
            break;
        }
        if (n == 0) {
            snprintf(err, sizeof(err), "El PC cerro la conexion");
            ok = false;
            break;
        }
        crc = crc32_update(crc, buf, (size_t)n);
        if (!wq_write(&wq, buf, (size_t)n, err, sizeof(err))) {
            ok = false;
            break;
        }

        done += (unsigned long long)n;
        if (osGetTime() - last_draw >= 200) {
            u64 now = osGetTime();
            u64 dt = now - speed_time;
            if (dt >= 400) {
                if (done >= speed_done)
                    speed = (unsigned long long)
                        ((double)(done - speed_done) * 1000.0 / (double)dt);
                speed_time = now;
                speed_done = done;
            }
            draw_transfer(srv, raw, done, total, speed);
            present_frame();
            last_draw = now;
        }
    }

    /* Enviamos el ultimo trozo y esperamos a que la SD termine. */
    if (ok && !wq_flush(&wq, err, sizeof(err)))
        ok = false;
    if (!wq_finish(&wq)) {
        if (ok && !err[0])
            snprintf(err, sizeof(err), "%s", wq.err);
        ok = false;
    }
    FSFILE_Close(out);
    srv->state->last_secs =
        (unsigned)((osGetTime() - srv->transfer_start) / 1000);

    if (ok && !cancelled) {
        u32 actual = crc ^ 0xFFFFFFFFu;
        srv->state->last_crc = actual;
        if (actual != expected_crc) {
            snprintf(err, sizeof(err),
                     "CRC incorrecto: esperado %08lX, calculado %08lX",
                     (unsigned long)expected_crc, (unsigned long)actual);
            srv->state->crc_failed = true;
            ok = false;
        } else {
            srv->state->crc_ok = true;
        }
    }

    if (!ok || cancelled) {
        remove(full);
        srv->state->last_ok = false;
        if (cancelled)
            snprintf(msg, sizeof(msg), "#%s> cancelado", raw);
        else
            snprintf(msg, sizeof(msg), "#%s> error: %s", raw, err);
        set_error_notice(srv->state, "%s", msg);
        send_simple(fd, "400 Bad Request", msg);
    } else {
        char size[32];
        fmt_size(size, sizeof(size), total);
        srv->state->last_ok = true;
        set_notice(srv->state, "#%s> guardado (CRC OK, %u s)",
                   raw, srv->state->last_secs);
        snprintf(msg, sizeof(msg),
                 "Guardado correctamente: %s (%s) en %u s. CRC OK %08lX.",
                 raw, size, srv->state->last_secs,
                 (unsigned long)srv->state->last_crc);
        send_simple(fd, "200 OK", msg);
    }
    srv->transferring = false;
    op_end();
}

/* ------------------------------------------------------------------ */
/* Servidor HTTP                                                       */
/* ------------------------------------------------------------------ */

/* Mismo bloqueo que usa 3hs (ctr/dmn.cc): mantiene el WiFi en estado
   infrastructura activo y evita el ahorro de energia durante la subida. */
static void upload_wifi_lock(void)
{
    aptSetSleepAllowed(false);
    NDMU_EnterExclusiveState(NDM_EXCLUSIVE_STATE_INFRASTRUCTURE);
    NDMU_LockState();
}

static void upload_wifi_unlock(void)
{
    NDMU_UnlockState();
    NDMU_LeaveExclusiveState();
    aptSetSleepAllowed(true);
}

static void handle_request(Server *srv, int fd, const char *hdr, size_t len,
                           size_t body_off, size_t body_len)
{
    char target[MAX_PATH];

    if (!strncmp(hdr, "POST /upload", 12)) {
        bool home_was_allowed = aptIsHomeAllowed();
        aptSetHomeAllowed(false);   /* como 3hs durante la instalacion */
        upload_wifi_lock();
        handle_upload(srv, fd, hdr, len, hdr + body_off, body_len);
        upload_wifi_unlock();
        aptSetHomeAllowed(home_was_allowed);
    } else if (!strncmp(hdr, "GET /api/dest", 13) &&
               (hdr[13] == ' ' || hdr[13] == '?')) {
        handle_api_get_dest(fd, srv->state);
    } else if (!strncmp(hdr, "POST /api/dest", 14) && hdr[14] == ' ') {
        handle_api_set_dest(srv, fd, hdr + body_off, body_len);
    } else if (!strncmp(hdr, "GET /api/list", 13) &&
               (hdr[13] == ' ' || hdr[13] == '?')) {
        if (!request_target(hdr, target, sizeof(target))) {
            send_json_msg(fd, "400 Bad Request", false, "Peticion no valida.");
            return;
        }
        {
            const char *q = strchr(target, '?');
            handle_api_list(fd, q ? q + 1 : "");
        }
    } else if (!strncmp(hdr, "POST /api/zip", 13) && hdr[13] == ' ') {
        handle_api_zip(srv, fd, hdr + body_off, body_len);
    } else if (!strncmp(hdr, "POST /api/op", 12) && hdr[12] == ' ') {
        handle_api_op(srv, fd, hdr + body_off, body_len);
    } else if (!strncmp(hdr, "GET /api/download", 17) &&
               (hdr[17] == ' ' || hdr[17] == '?')) {
        if (!request_target(hdr, target, sizeof(target))) {
            send_json_msg(fd, "400 Bad Request", false, "Peticion no valida.");
            return;
        }
        {
            const char *q = strchr(target, '?');
            handle_api_download(srv, fd, q ? q + 1 : "");
        }
    } else if (!strncmp(hdr, "GET /favicon.ico", 16)) {
        send_simple(fd, "204 No Content", "");
    } else if (!strncmp(hdr, "GET /", 5) && (hdr[5] == ' ' || hdr[5] == '?')) {
        send_index(fd);
    } else {
        send_simple(fd, "404 Not Found", "Pagina no encontrada.");
    }
}

static void server_poll(Server *srv)
{
    if (!srv->listening)
        return;

    /* Aceptamos todas las conexiones pendientes antes de leerlas. */
    for (;;) {
        struct sockaddr_in peer;
        socklen_t peer_len = sizeof(peer);
        int fd = accept(srv->fd, (struct sockaddr *)&peer, &peer_len);
        int slot = -1;

        if (fd < 0) {
            if (errno == EINTR)
                continue;
            break; /* EAGAIN: no hay mas clientes ahora mismo. */
        }
        for (int i = 0; i < MAX_CLIENTS; ++i) {
            if (!g_slots[i].used) {
                slot = i;
                break;
            }
        }
        if (slot < 0) {
            send_simple(fd, "503 Service Unavailable", "Demasiadas conexiones.");
            close_client(fd);
            continue;
        }
        memset(&g_slots[slot], 0, sizeof(ClientSlot));
        g_slots[slot].fd = fd;
        g_slots[slot].used = true;
        g_slots[slot].deadline = osGetTime() + 5000;
    }

    /* Cabeceras sin bloquear. */
    for (int i = 0; i < MAX_CLIENTS; ++i) {
        ClientSlot *c = &g_slots[i];
        int n;

        if (!c->used)
            continue;
        /* Seguimos leyendo si falta parte del cuerpo de una peticion /api. */
        if (c->hdr_done && !(c->need_body && c->len < c->need_body))
            continue;
        if (osGetTime() > c->deadline) {
            close_client(c->fd);
            c->used = false;
            continue;
        }
        if (c->len >= CLIENT_HDR - 1) {
            close_client(c->fd);
            c->used = false;
            continue;
        }
        n = recv(c->fd, c->hdr + c->len, CLIENT_HDR - 1 - c->len,
                 MSG_DONTWAIT);
        if (n > 0) {
            const char *end;

            c->len += (size_t)n;
            c->hdr[c->len] = '\0';
            if ((unsigned char)c->hdr[0] < 0x41 ||
                (unsigned char)c->hdr[0] > 0x7a) {
                close_client(c->fd);
                c->used = false;
                continue;
            }
            end = strstr(c->hdr, "\r\n\r\n");
            if (end) {
                size_t off = (size_t)(end + 4 - c->hdr);

                c->hdr_done = true;
                c->body_off = off;
                c->body_len = c->len - off;
                /* Las peticiones /api son pequenas: esperamos a tener el
                   cuerpo completo antes de ejecutarlas. /upload se lee
                   directamente en handle_upload y no entra aqui. */
                if (!strncmp(c->hdr, "POST /api/", 10)) {
                    const char *cl = find_header(c->hdr, c->len,
                                                 "Content-Length");
                    if (cl) {
                        char *ep = NULL;
                        unsigned long want = strtoul(cl, &ep, 10);

                        if (want > CLIENT_HDR - off) {
                            send_json_msg(c->fd, "413 Payload Too Large",
                                          false, "Peticion demasiado grande.");
                            close_client(c->fd);
                            c->used = false;
                            continue;
                        }
                        if (want > 0)
                            c->need_body = off + (size_t)want;
                    }
                }
            }
        } else if (n < 0) {
            if (errno == EINTR || errno == EAGAIN || errno == EWOULDBLOCK)
                continue;
            close_client(c->fd);
            c->used = false;
        } else {
            close_client(c->fd);
            c->used = false;
        }
    }

    for (int i = 0; i < MAX_CLIENTS; ++i) {
        ClientSlot *c = &g_slots[i];

        if (!c->used || !c->hdr_done)
            continue;
        if (c->need_body && c->len < c->need_body)
            continue;   /* falta parte del cuerpo de la peticion /api */
        handle_request(srv, c->fd, c->hdr, c->len,
                       c->body_off, c->len - c->body_off);
        close_client(c->fd);
        c->used = false;
    }
}

/* ------------------------------------------------------------------ */
/* Programa principal                                                  */
/* ------------------------------------------------------------------ */

int main(void)
{
    AppState st;
    Server srv;

    memset(&st, 0, sizeof(st));
    memset(&srv, 0, sizeof(srv));

    crc32_init();
    gfxInitDefault();
    consoleInit(GFX_TOP, &g_top);
    consoleInit(GFX_BOTTOM, &g_bottom);

    /* Volvemos a activar el doble buffer que consoleInit desactivo. */
    gfxSetDoubleBuffering(GFX_TOP, true);
    gfxSetDoubleBuffering(GFX_BOTTOM, true);
    refresh_console_buffers();

    romfsInit();
    acInit();
    ndmuInit();

    strcpy(st.dest, "/3ds/Recibe");
    if (!ensure_dir(st.dest)) {
        strcpy(st.dest, "/");
        set_error_notice(&st, "#sistema> no se pudo crear /3ds/Recibe");
    }

    srv.fd = -1;
    srv.state = &st;
    srv.next_retry = 0;

    while (aptMainLoop()) {
        u32 kDown;

        hidScanInput();
        kDown = hidKeysDown();

        /* START siempre sale; durante una subida ademas la cancela. */
        if (g_quit || ((kDown & KEY_START) && !srv.transferring))
            break;

        if (!srv.listening) {
            if (osGetTime() >= srv.next_retry) {
                srv.next_retry = osGetTime() + 2000;
                net_try_start(&srv);
            }
        } else {
            server_poll(&srv);
        }

        /* Durante una descarga/compresion/etc. la propia operacion pinta y
           hace swap;redibujar aqui hacia parpadear entre dos pantallas. */
        if (!g_operation) {
            draw_top(&st, &srv);
            draw_bottom(&st);
            present_frame();
        }
    }

    if (srv.fd >= 0)
        close(srv.fd);
    if (srv.listening) {
        socExit();
        free(srv.soc_buf);
        srv.soc_buf = NULL;
    }
    ndmuExit();
    acExit();
    romfsExit();
    gfxExit();

    return 0;
}
