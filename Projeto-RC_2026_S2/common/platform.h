/* platform.h - camada de portabilidade (Windows / Linux / macOS)
 
 * O projeto foi escrito para Windows (Winsock + API Win32). Para rodar em
 * qualquer máquina, este arquivo faz duas coisas:
 *
 *  1) No Windows: NÃO muda nada. Só declara as funções auxiliares plat_*
 *     (listar pasta, apagar, substituir arquivo...) usando EXATAMENTE as mesmas
 *     chamadas da API Win32 que o servidor já usava.
 *
 *  2) No Linux/macOS: oferece, com os MESMOS nomes do Windows, o pequeno
 *     subconjunto da API que o código usa (SOCKET, closesocket,
 *     CRITICAL_SECTION, eventos, threads...), implementado com a API POSIX
 *     (BSD sockets + pthreads). Assim server.c e client.c continuam com a
 *     mesma lógica nas duas plataformas.
 *
 * Incluído por protocol.h, depois dos headers do sistema.*/

#ifndef PLATFORM_H
#define PLATFORM_H

#include <stdint.h>
#include <stddef.h>
#include <stdio.h>
#include <stdlib.h>
#include <string.h>

/*  Tipos auxiliares comuns */
typedef struct {
    int      is_dir;   /* 1 = pasta                        */
    uint64_t size;     /* tamanho em bytes (arquivos)      */
} PlatFileInfo;

/* Resultado de plat_delete_file() */
#define PLAT_DEL_NOTFOUND 1
#define PLAT_DEL_DENIED   2
#define PLAT_DEL_BUSY     3
#define PLAT_DEL_OTHER    4

typedef struct PlatDir PlatDir;   /* listagem do diretório atual */

#ifdef _WIN32
/*  WINDOWS: mesmas chamadas Win32 de antes, agora atrás de plat_*          */
#include <direct.h>
#include <process.h>
#include <winerror.h>   /* ERROR_FILE_NOT_FOUND etc. (alguns MinGW antigos não incluem via windows.h) */
#ifndef ERROR_FILE_NOT_FOUND
#define ERROR_FILE_NOT_FOUND 2L
#endif
#ifndef ERROR_PATH_NOT_FOUND
#define ERROR_PATH_NOT_FOUND 3L
#endif
#ifndef ERROR_ACCESS_DENIED
#define ERROR_ACCESS_DENIED 5L
#endif
#ifndef ERROR_SHARING_VIOLATION
#define ERROR_SHARING_VIOLATION 32L
#endif

typedef int plat_socklen_t;

#define plat_chdir  _chdir
#define plat_getcwd _getcwd

struct PlatDir {
    WIN32_FIND_DATAA fd;
    HANDLE h;
    int first;
};

static inline PlatDir *plat_dir_open(void)
{
    PlatDir *d = (PlatDir *)calloc(1, sizeof(PlatDir));
    if (d == NULL) return NULL;
    d->h = FindFirstFileA("*", &d->fd);
    if (d->h == INVALID_HANDLE_VALUE) { free(d); return NULL; }
    d->first = 1;
    return d;
}

/* devolve 1 com uma entrada, 0 no fim da listagem */
static inline int plat_dir_next(PlatDir *d, char *name, size_t name_size, int *is_dir, uint64_t *size)
{
    if (d == NULL) return 0;
    for (;;) {
        if (d->first) d->first = 0;
        else if (!FindNextFileA(d->h, &d->fd)) return 0;
        if (strcmp(d->fd.cFileName, ".") == 0 || strcmp(d->fd.cFileName, "..") == 0) continue;
        snprintf(name, name_size, "%s", d->fd.cFileName);
        *is_dir = (d->fd.dwFileAttributes & FILE_ATTRIBUTE_DIRECTORY) ? 1 : 0;
        *size = ((uint64_t)d->fd.nFileSizeHigh << 32) | d->fd.nFileSizeLow;
        return 1;
    }
}

static inline void plat_dir_close(PlatDir *d)
{
    if (d == NULL) return;
    FindClose(d->h);
    free(d);
}

/* 0 = existe (preenche info); -1 = não existe */
static inline int plat_stat(const char *name, PlatFileInfo *info)
{
    WIN32_FILE_ATTRIBUTE_DATA a;
    if (!GetFileAttributesExA(name, GetFileExInfoStandard, &a)) return -1;
    info->is_dir = (a.dwFileAttributes & FILE_ATTRIBUTE_DIRECTORY) ? 1 : 0;
    info->size = ((uint64_t)a.nFileSizeHigh << 32) | a.nFileSizeLow;
    return 0;
}

/* renomeia tmp -> final, substituindo o destino. 0 = ok; senão código de erro */
static inline unsigned long plat_replace_file(const char *tmp, const char *final_name)
{
    if (MoveFileExA(tmp, final_name, MOVEFILE_REPLACE_EXISTING)) return 0;
    {
        unsigned long e = (unsigned long)GetLastError();
        return e != 0 ? e : 1UL;
    }
}

/* apaga um arquivo. 0 = ok; senão -1, e kind e raw descrevem o erro */
static inline int plat_delete_file(const char *name, int *kind, unsigned long *raw)
{
    DWORD e;
    if (DeleteFileA(name)) return 0;
    e = GetLastError();
    *raw = (unsigned long)e;
    switch (e) {
    case ERROR_FILE_NOT_FOUND:
    case ERROR_PATH_NOT_FOUND:      *kind = PLAT_DEL_NOTFOUND; break;
    case ERROR_ACCESS_DENIED:       *kind = PLAT_DEL_DENIED;   break;
    case ERROR_SHARING_VIOLATION:   *kind = PLAT_DEL_BUSY;     break;
    default:                        *kind = PLAT_DEL_OTHER;    break;
    }
    return -1;
}

/* caminho completo do executável; devolve o tamanho (0 = falhou) */
static inline size_t plat_exe_path(char *out, size_t size)
{
    DWORD n = GetModuleFileNameA(NULL, out, (DWORD)size);
    if (n == 0 || n >= size) return 0;
    return (size_t)n;
}

static inline int plat_mkdir(const char *path)
{
    CreateDirectoryA(path, NULL);   /* se já existe, tudo bem */
    return 0;
}

#else
/* ======================================================================== */
/*  LINUX / macOS: nomes do Windows implementados com POSIX                 */
/* ======================================================================== */
#include <errno.h>
#include <signal.h>
#include <time.h>
#include <limits.h>
#include <dirent.h>
#include <unistd.h>
#include <pthread.h>
#include <strings.h>
#include <sys/stat.h>
#include <sys/types.h>
#ifdef __APPLE__
#include <mach-o/dyld.h>
#endif

typedef socklen_t plat_socklen_t;

/* ---- sockets ----------------------------------------------------------- */
typedef int SOCKET;
#define INVALID_SOCKET  (-1)
#define SOCKET_ERROR    (-1)
#define closesocket(s)  close(s)
#define SD_SEND         SHUT_WR
#define SD_BOTH         SHUT_RDWR

/* erros: em POSIX vêm de errno. No Windows, o timeout de recv() é
 * WSAETIMEDOUT; no Linux é EAGAIN/EWOULDBLOCK, então traduzimos. */
static inline int plat_net_error(void)
{
    int e = errno;
    if (e == EAGAIN || e == EWOULDBLOCK) return ETIMEDOUT;
    return e;
}
#define WSAGetLastError()   plat_net_error()
#define WSAEADDRINUSE       EADDRINUSE
#define WSAECONNREFUSED     ECONNREFUSED
#define WSAETIMEDOUT        ETIMEDOUT
#define WSAECONNRESET       ECONNRESET
#define WSAECONNABORTED     ECONNABORTED
#define WSAEACCES           EACCES
#define WSAENETUNREACH      ENETUNREACH
#define WSAEHOSTUNREACH     EHOSTUNREACH
#define WSAENOTSOCK         ENOTSOCK
#define WSAEINTR            EINTR
#define WSAEADDRNOTAVAIL    EADDRNOTAVAIL
#define WSAHOST_NOT_FOUND   100001      /* sem equivalente em errno */
#define WSAESHUTDOWN        ESHUTDOWN

/* ---- tipos e constantes da Win32 usados pelo código -------------------- */
typedef uint32_t DWORD;
typedef int      BOOL;
#ifndef TRUE
#define TRUE  1
#endif
#ifndef FALSE
#define FALSE 0
#endif
#define MAX_PATH     1024
#define INFINITE     0xFFFFFFFFu
#define WAIT_OBJECT_0 0
#define WAIT_TIMEOUT  258
#define __stdcall
#define _stricmp     strcasecmp
#define _strnicmp    strncasecmp

/* ---- seções críticas (recursivas, como no Windows) ---------------------- */
typedef pthread_mutex_t CRITICAL_SECTION;

static inline void InitializeCriticalSection(CRITICAL_SECTION *cs)
{
    pthread_mutexattr_t a;
    pthread_mutexattr_init(&a);
    pthread_mutexattr_settype(&a, PTHREAD_MUTEX_RECURSIVE);
    pthread_mutex_init(cs, &a);
    pthread_mutexattr_destroy(&a);
}
static inline void DeleteCriticalSection(CRITICAL_SECTION *cs) { pthread_mutex_destroy(cs); }
static inline void EnterCriticalSection(CRITICAL_SECTION *cs)  { pthread_mutex_lock(cs); }
static inline void LeaveCriticalSection(CRITICAL_SECTION *cs)  { pthread_mutex_unlock(cs); }

/* ---- HANDLE: evento ou thread ------------------------------------------ */
#define PLAT_H_EVENT  1
#define PLAT_H_THREAD 2

struct plat_handle {
    int kind;
    /* evento */
    pthread_mutex_t m;
    pthread_cond_t  c;
    int signaled;
    int manual;
    /* thread */
    pthread_t th;
    int joined;
};
typedef struct plat_handle *HANDLE;

/* CreateEvent(NULL, manual_reset, estado_inicial, NULL) */
static inline HANDLE CreateEvent(void *attr, BOOL manual, BOOL initial, const char *name)
{
    HANDLE h = (HANDLE)calloc(1, sizeof(*h));
    (void)attr; (void)name;
    if (h == NULL) return NULL;
    h->kind = PLAT_H_EVENT;
    h->manual = manual ? 1 : 0;
    h->signaled = initial ? 1 : 0;
    pthread_mutex_init(&h->m, NULL);
    pthread_cond_init(&h->c, NULL);
    return h;
}

static inline BOOL SetEvent(HANDLE h)
{
    pthread_mutex_lock(&h->m);
    h->signaled = 1;
    pthread_cond_broadcast(&h->c);
    pthread_mutex_unlock(&h->m);
    return TRUE;
}

/* espera um evento (com timeout em ms) ou o término de uma thread */
static inline DWORD WaitForSingleObject(HANDLE h, DWORD ms)
{
    if (h->kind == PLAT_H_THREAD) {
        if (!h->joined) { pthread_join(h->th, NULL); h->joined = 1; }
        return WAIT_OBJECT_0;
    }
    pthread_mutex_lock(&h->m);
    if (ms == INFINITE) {
        while (!h->signaled) pthread_cond_wait(&h->c, &h->m);
    } else {
        struct timespec ts;
        clock_gettime(CLOCK_REALTIME, &ts);
        ts.tv_sec  += ms / 1000;
        ts.tv_nsec += (long)(ms % 1000) * 1000000L;
        if (ts.tv_nsec >= 1000000000L) { ts.tv_sec++; ts.tv_nsec -= 1000000000L; }
        while (!h->signaled) {
            if (pthread_cond_timedwait(&h->c, &h->m, &ts) == ETIMEDOUT) break;
        }
        if (!h->signaled) { pthread_mutex_unlock(&h->m); return WAIT_TIMEOUT; }
    }
    if (!h->manual) h->signaled = 0;   /* auto-reset */
    pthread_mutex_unlock(&h->m);
    return WAIT_OBJECT_0;
}

static inline BOOL CloseHandle(HANDLE h)
{
    if (h == NULL) return FALSE;
    if (h->kind == PLAT_H_THREAD) {
        if (!h->joined) pthread_detach(h->th);   /* ninguém vai esperar por ela */
    } else {
        pthread_mutex_destroy(&h->m);
        pthread_cond_destroy(&h->c);
    }
    free(h);
    return TRUE;
}

/* ---- threads: _beginthreadex ------------------------------------------- */
struct plat_thread_start {
    unsigned (*fn)(void *);
    void *arg;
};

static inline void *plat_thread_main(void *p)
{
    struct plat_thread_start st = *(struct plat_thread_start *)p;
    free(p);
    st.fn(st.arg);
    return NULL;
}

static inline uintptr_t _beginthreadex(void *security, unsigned stack, unsigned (*fn)(void *),
                                void *arg, unsigned flags, unsigned *id)
{
    HANDLE h;
    struct plat_thread_start *st;
    (void)security; (void)stack; (void)flags;
    if (id != NULL) *id = 0;
    h  = (HANDLE)calloc(1, sizeof(*h));
    st = (struct plat_thread_start *)malloc(sizeof(*st));
    if (h == NULL || st == NULL) { free(h); free(st); return 0; }
    h->kind = PLAT_H_THREAD;
    st->fn = fn;
    st->arg = arg;
    if (pthread_create(&h->th, NULL, plat_thread_main, st) != 0) {
        free(h); free(st);
        return 0;
    }
    return (uintptr_t)h;
}

/* ---- relógio ------------------------------------------------------------ */
static inline DWORD GetTickCount(void)
{
    struct timespec ts;
    clock_gettime(CLOCK_MONOTONIC, &ts);
    return (DWORD)((uint64_t)ts.tv_sec * 1000u + (uint64_t)ts.tv_nsec / 1000000u);
}

/* ---- arquivos e pastas -------------------------------------------------- */
#define plat_chdir  chdir
#define plat_getcwd getcwd

struct PlatDir {
    char   **names;
    size_t   count, pos;
};

static inline int plat_name_cmp(const void *a, const void *b)
{
    return strcasecmp(*(char *const *)a, *(char *const *)b);
}

static inline int plat_stat(const char *name, PlatFileInfo *info)
{
    struct stat st;
    if (stat(name, &st) != 0) return -1;
    info->is_dir = S_ISDIR(st.st_mode) ? 1 : 0;
    info->size = (uint64_t)st.st_size;
    return 0;
}

/* lê todos os nomes e ordena (sem diferenciar maiúsculas), como o NTFS faz */
static inline PlatDir *plat_dir_open(void)
{
    DIR *dp = opendir(".");
    struct dirent *e;
    PlatDir *d;
    size_t cap = 16;
    if (dp == NULL) return NULL;
    d = (PlatDir *)calloc(1, sizeof(PlatDir));
    if (d == NULL) { closedir(dp); return NULL; }
    d->names = (char **)malloc(cap * sizeof(char *));
    if (d->names == NULL) { free(d); closedir(dp); return NULL; }
    while ((e = readdir(dp)) != NULL) {
        if (strcmp(e->d_name, ".") == 0 || strcmp(e->d_name, "..") == 0) continue;
        if (d->count == cap) {
            char **n = (char **)realloc(d->names, cap * 2 * sizeof(char *));
            if (n == NULL) break;
            d->names = n; cap *= 2;
        }
        d->names[d->count] = strdup(e->d_name);
        if (d->names[d->count] != NULL) d->count++;
    }
    closedir(dp);
    qsort(d->names, d->count, sizeof(char *), plat_name_cmp);
    return d;
}

static inline int plat_dir_next(PlatDir *d, char *name, size_t name_size, int *is_dir, uint64_t *size)
{
    PlatFileInfo fi;
    if (d == NULL || d->pos >= d->count) return 0;
    snprintf(name, name_size, "%s", d->names[d->pos++]);
    if (plat_stat(name, &fi) != 0) { fi.is_dir = 0; fi.size = 0; }
    *is_dir = fi.is_dir;
    *size = fi.size;
    return 1;
}

static inline void plat_dir_close(PlatDir *d)
{
    size_t i;
    if (d == NULL) return;
    for (i = 0; i < d->count; i++) free(d->names[i]);
    free(d->names);
    free(d);
}

static inline unsigned long plat_replace_file(const char *tmp, const char *final_name)
{
    if (rename(tmp, final_name) == 0) return 0;   /* rename() já substitui o destino */
    return errno != 0 ? (unsigned long)errno : 1UL;
}

static inline int plat_delete_file(const char *name, int *kind, unsigned long *raw)
{
    if (unlink(name) == 0) return 0;
    *raw = (unsigned long)errno;
    switch (errno) {
    case ENOENT: case ENOTDIR:                 *kind = PLAT_DEL_NOTFOUND; break;
    case EACCES: case EPERM: case EISDIR:
    case EROFS:                                *kind = PLAT_DEL_DENIED;   break;
    case EBUSY: case ETXTBSY:                  *kind = PLAT_DEL_BUSY;     break;
    default:                                   *kind = PLAT_DEL_OTHER;    break;
    }
    return -1;
}

static inline size_t plat_exe_path(char *out, size_t size)
{
#ifdef __APPLE__
    uint32_t sz = (uint32_t)size;
    if (_NSGetExecutablePath(out, &sz) != 0) return 0;
    return strlen(out);
#else
    ssize_t n = readlink("/proc/self/exe", out, size - 1);
    if (n <= 0) return 0;
    out[n] = '\0';
    return (size_t)n;
#endif
}

static inline int plat_mkdir(const char *path)
{
    return mkdir(path, 0755);   /* se já existe, falha sem problema */
}

#endif /* _WIN32 */

#endif /* PLATFORM_H */
