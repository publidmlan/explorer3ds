/*
 * Recibe3DS - recibe archivos desde un PC en la misma red local.
 *
 * La 3DS abre un servidor HTTP muy pequeño. Desde el PC se abre
 * http://<IP-de-la-3DS>:8080/ y se seleccionan los archivos.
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

#define PORT            8080
#define MAX_PATH        512
#define MAX_NAME        256
#define MAX_ENTRIES     16
#define MAX_CLIENTS     4
#define CLIENT_HDR      8192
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

/* La pagina va embebida en el ejecutable: asi no dependemos de que RomFS
   este montado ni de fseek/ftell en el dispositivo romfs:. */

typedef struct {
    char    dest[MAX_PATH];      /* Carpeta elegida en la 3DS */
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
} AppState;

typedef struct {
    char    cwd[MAX_PATH];
    char    names[MAX_ENTRIES][MAX_NAME];
    int     count;
    int     sel;
    int     first;
} Browser;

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
    vsnprintf(st->notice, sizeof(st->notice), fmt, ap);
    st->notice_until = osGetTime() + NOTICE_MS;
    st->notice_err = err;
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
/* Explorador de carpetas (pantalla inferior)                          */
/* ------------------------------------------------------------------ */

static int cmp_names(const void *a, const void *b)
{
    return strcmp((const char *)a, (const char *)b);
}

static void browser_open(Browser *b, const char *path)
{
    DIR *d;
    struct dirent *e;
    struct stat st;
    char full[MAX_PATH];

    snprintf(b->cwd, sizeof(b->cwd), "%s", path);
    b->count = 0;
    b->sel = 0;
    b->first = 0;

    d = opendir(b->cwd);
    if (!d)
        return;

    while ((e = readdir(d)) != NULL && b->count < MAX_ENTRIES) {
        if (!strcmp(e->d_name, ".") || !strcmp(e->d_name, ".."))
            continue;
        if (!join_path(full, sizeof(full), b->cwd, e->d_name))
            continue;
        if (stat(full, &st) != 0 || !S_ISDIR(st.st_mode))
            continue;
        snprintf(b->names[b->count], sizeof(b->names[0]), "%s", e->d_name);
        b->count++;
    }
    closedir(d);

    qsort(b->names, (size_t)b->count, sizeof(b->names[0]), cmp_names);
}

static void browser_go_up(Browser *b)
{
    size_t len = strlen(b->cwd);
    while (len > 1 && b->cwd[len - 1] == '/')
        len--;
    while (len > 1 && b->cwd[len - 1] != '/')
        len--;
    if (len > 1)
        len--;
    if (len < 1)
        len = 1;
    b->cwd[len] = '\0';
    browser_open(b, b->cwd);
}

static void browser_input(Browser *b, AppState *st, u32 keys)
{
    if (keys & KEY_UP) {
        if (b->sel > 0)
            b->sel--;
        if (b->sel < b->first)
            b->first = b->sel;
    }
    if (keys & KEY_DOWN) {
        if (b->sel < b->count - 1)
            b->sel++;
        if (b->sel >= b->first + MAX_ENTRIES)
            b->first = b->sel - MAX_ENTRIES + 1;
    }
    if ((keys & KEY_A) && b->count > 0) {
        char next[MAX_PATH];
        if (join_path(next, sizeof(next), b->cwd, b->names[b->sel]))
            browser_open(b, next);
        else
            set_error_notice(st, "Ruta demasiado larga");
    }
    if (keys & KEY_B) {
        browser_go_up(b);
    }
    if (keys & KEY_R) {
        browser_open(b, "/");
    }
    if (keys & KEY_Y) {
        snprintf(st->dest, sizeof(st->dest), "%s", b->cwd);
        set_notice(st, "Destino cambiado");
    }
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

    printf("%s=== RECEPTOR ARCHIVOS 3DS === por dmlan%s\n",
           CONSOLE_CYAN, CONSOLE_RESET);
    printf("\n");
    printf("WiFi: %s\n", srv->listening ? "conectado" : "sin conexion");
    printf("IP:   %s\n", g_ip);
    printf("PC:   http://%s:%d/\n", g_ip, PORT);
    printf("\n");
    printf("Destino: ");
    print_tail(st->dest, 37);
    printf("\n");
    printf("Destino = carpeta actual de la pantalla baja.\n");
    printf("\n");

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
        if (srv->transferring) {
            printf("Tiempo: %u s\n",
                   (unsigned)((osGetTime() - srv->transfer_start) / 1000));
        } else {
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

static void draw_browser(Browser *b, AppState *st)
{
    int i;
    bool show_notice = st->notice[0] && osGetTime() < st->notice_until;

    consoleSelect(&g_bottom);
    printf("\x1b[2J\x1b[H");

    printf("%sCARPETA DESTINO%s\n", CONSOLE_CYAN, CONSOLE_RESET);
    printf("Actual: ");
    print_tail(st->dest, 31);
    printf("\n\n");

    printf("%sCarpetas:%s\n", CONSOLE_YELLOW, CONSOLE_RESET);
    if (b->count == 0) {
        printf("  (sin subcarpetas)\n");
    } else {
        for (i = 0; i < MAX_ENTRIES && i < b->count; ++i) {
            int idx = b->first + i;
            if (idx >= b->count)
                break;
            if (idx == b->sel) {
                printf("%s> ", CONSOLE_GREEN);
                print_tail(b->names[idx], 36);
                printf("%s\n", CONSOLE_RESET);
            } else {
                printf("  ");
                print_tail(b->names[idx], 36);
                printf("\n");
            }
        }
    }

    printf("\n");
    printf("Arriba/Abajo: elegir\n");
    printf("A: entrar    B: subir\n");
    printf("Y: confirmar destino\n");
    printf("R: ir a la raiz\n");
    printf("START: salir\n");

    if (show_notice) {
        printf("\n%s", st->notice_err ? CONSOLE_RED : CONSOLE_YELLOW);
        print_tail(st->notice, 38);
        printf("%s\n", CONSOLE_RESET);
    }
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
    printf("START: cancelar\n");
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
        set_error_notice(srv->state, "Sin memoria para la red");
        return false;
    }

    if (R_FAILED(socInit(srv->soc_buf, SOC_BUFFERSIZE))) {
        free(srv->soc_buf);
        srv->soc_buf = NULL;
        set_error_notice(srv->state, "No se pudo iniciar SOCU");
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
        set_error_notice(srv->state, "IP de WiFi no valida");
        return false;
    }
    snprintf(g_ip, sizeof(g_ip), "%s", inet_ntoa(ip));

    srv->fd = socket(AF_INET, SOCK_STREAM, IPPROTO_IP);
    if (srv->fd < 0) {
        socExit();
        free(srv->soc_buf);
        srv->soc_buf = NULL;
        set_error_notice(srv->state, "No se pudo crear el socket");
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
        set_error_notice(srv->state, "No se pudo abrir el puerto 8080");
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
    static char value[512];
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

static void url_decode(char *dst, size_t cap, const char *src)
{
    size_t j = 0;

    for (size_t i = 0; src[i] && j + 1 < cap; ++i) {
        int hi = hexval(src[i + 1]);
        int lo = hexval(src[i + 2]);
        if (src[i] == '%' && hi >= 0 && lo >= 0) {
            dst[j++] = (char)((hi << 4) | lo);
            i += 2;
        } else {
            dst[j++] = src[i];
        }
    }
    dst[j] = '\0';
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

static void send_index(int fd)
{
    /* Leemos el fichero sin fseek/ftell: algunos montajes romfs no informan
       bien del tamano y eso deja Content-Length: 0 (pagina en blanco). */
    static char buf[16384];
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
    char *endp = NULL;
    u32 expected_crc, crc;
    unsigned long long total;
    char raw[MAX_NAME];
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

    if (strlen(srv->state->dest) + strlen(raw) + 2 >= sizeof(full)) {
        send_simple(fd, "500 Internal Server Error", "Ruta destino demasiado larga.");
        return;
    }
    make_unique_path(full, sizeof(full), srv->state->dest, raw);

    /* Igual que 3hs: ruta UTF-16, FSUSER_OpenFileDirectly y tamano final
       reservado con FSFILE_SetSize antes de escribir el primer byte. */
    ulen = utf8_to_utf16(upath, (const uint8_t *)full, strlen(full));
    if (ulen < 0 || (size_t)ulen >= MAX_PATH - 1) {
        send_simple(fd, "500 Internal Server Error",
                    "Ruta destino no valida para la SD.");
        set_error_notice(srv->state, "Ruta destino no valida");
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
        set_error_notice(srv->state, "Error: no se pudo crear el archivo");
        return;
    }
    fres = FSFILE_SetSize(out, total);
    if (R_FAILED(fres)) {
        FSFILE_Close(out);
        snprintf(msg, sizeof(msg), "No se pudo reservar el archivo: %08lX",
                 (unsigned long)fres);
        send_simple(fd, "500 Internal Server Error", msg);
        set_error_notice(srv->state, "Error: no se pudo reservar el archivo");
        return;
    }

    srv->transferring = true;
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
        if (hidKeysHeld() & KEY_START) {
            cancelled = true;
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
        set_error_notice(srv->state, "%s",
                         cancelled ? "Transferencia cancelada" : err);
        snprintf(msg, sizeof(msg), "%s", cancelled ? "Cancelado desde la 3DS." : err);
        send_simple(fd, "400 Bad Request", msg);
    } else {
        char size[32];
        fmt_size(size, sizeof(size), total);
        srv->state->last_ok = true;
        set_notice(srv->state, "Guardado: %s (CRC OK) en %u s",
                   raw, srv->state->last_secs);
        snprintf(msg, sizeof(msg),
                 "Guardado correctamente: %s (%s) en %u s. CRC OK %08lX.",
                 raw, size, srv->state->last_secs,
                 (unsigned long)srv->state->last_crc);
        send_simple(fd, "200 OK", msg);
    }
    srv->transferring = false;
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
    if (!strncmp(hdr, "POST /upload", 12)) {
        bool home_was_allowed = aptIsHomeAllowed();
        aptSetHomeAllowed(false);   /* como 3hs durante la instalacion */
        upload_wifi_lock();
        handle_upload(srv, fd, hdr, len, hdr + body_off, body_len);
        upload_wifi_unlock();
        aptSetHomeAllowed(home_was_allowed);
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

        if (!c->used || c->hdr_done)
            continue;
        if (osGetTime() > c->deadline) {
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
                c->hdr_done = true;
                c->body_off = (size_t)(end + 4 - c->hdr);
                c->body_len = c->len - c->body_off;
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
        handle_request(srv, c->fd, c->hdr, c->len,
                       c->body_off, c->body_len);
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
    Browser browser;
    Server srv;

    memset(&st, 0, sizeof(st));
    memset(&browser, 0, sizeof(browser));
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
        set_error_notice(&st, "No se pudo crear /3ds/Recibe");
    }
    browser_open(&browser, st.dest);

    srv.fd = -1;
    srv.state = &st;
    srv.next_retry = 0;

    while (aptMainLoop()) {
        u32 kDown;

        hidScanInput();
        kDown = hidKeysDown();

        /* Durante una subida START cancela (lo detecta handle_upload). */
        if ((kDown & KEY_START) && !srv.transferring)
            break;

        if (!srv.listening) {
            if (osGetTime() >= srv.next_retry) {
                srv.next_retry = osGetTime() + 2000;
                net_try_start(&srv);
            }
        } else {
            server_poll(&srv);
        }

        if (!srv.transferring) {
            browser_input(&browser, &st, kDown);

            /* La carpeta que se ve en pantalla es siempre el destino. Asi,
               despues de pulsar B se puede seguir navegando y el destino
               cambia automaticamente al subir de carpeta. */
            if (strcmp(st.dest, browser.cwd) != 0)
                snprintf(st.dest, sizeof(st.dest), "%s", browser.cwd);
        }

        draw_top(&st, &srv);
        if (!srv.transferring)
            draw_browser(&browser, &st);

        present_frame();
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
