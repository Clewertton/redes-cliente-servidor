/* *  server/server.c  —  Servidor FTP (protocolo próprio), MODO ATIVO
 * ----------------------------------------------------------------------------
 *  Uso:  server.exe [max_clientes]        (2 a 10; padrão: 10)
 *
 *  Responsabilidades do servidor:
 *   - Escutar na porta 20001/TCP (canal de CONTROLE).
 *   - Aceitar de 2 a 10 clientes simultâneos (uma thread de controle por
 *     cliente). Acima do limite: "Número de usuários excedido".
 *   - Manter uma TABELA DE CONTROLE com login e endereço socket de cada
 *     cliente, preenchida no LOGIN e conferida a CADA comando.
 *   - Abrir o canal de DADOS a partir da porta 20000 até o cliente (modo
 *     ativo) e usar uma THREAD DE DADOS por cliente para as transferências.
 *   - Comandos: LS, GET, PUT, DELETE, BIN, ASCII, QUIT (+ LOGIN e PORT).
 *   - Expor somente a pasta data/ (ao lado do server.exe).
 *
 *  Threads e dados compartilhados:
 *
 *    [main] -- accept() --> cria Session + [thread de controle] por cliente
 *                                 |
 *                                 |  "caixa de trabalho" (Job) protegida
 *                                 v  pelo CRITICAL_SECTION da sessão
 *                           [thread de dados] (LS/GET/PUT pelo canal 20000)
 *
 *    g_table (tabela de controle) é acessada por TODAS as threads de todos
 *    os clientes, por isso é protegida por g_table_lock.
 *
 *  Regra para evitar DEADLOCK: quando for preciso segurar dois locks, a ordem
 *  é sempre g_table_lock -> lock do console (dentro de safe_printf). Nunca o
 *  contrário. Nenhuma função segura g_table_lock e o lock da sessão juntas.*/

#include "protocol.h"   /* SEMPRE primeiro (ver comentário em protocol.h) */

#include <stdio.h>
#include <stdlib.h>
#include <string.h>

#define MAX_CLIENTS 10  /* limite máximo exigido pelo enunciado */
#define MIN_CLIENTS 2   /* limite mínimo exigido pelo enunciado */

/*  TABELA DE CONTROLE (global, compartilhada por todas as threads)         */
typedef struct {
    int  in_use;                    /* 1 = slot ocupado por uma conexão      */
    int  logged_in;                 /* 1 = já fez LOGIN                       */
    char username[MAX_USERNAME];    /* login (nome do usuário)               */
    struct sockaddr_in addr;        /* endereço socket (IP:porta) registrado */
    char addr_str[32];              /*   no LOGIN, em texto para exibição    */

    /* Arquivo que este cliente está usando numa transferência ("" = nenhum).
     * Serve para impedir conflitos ENTRE clientes, por exemplo: o cliente A
     * baixando "foto.png" enquanto o cliente B apaga ou sobrescreve o mesmo
     * arquivo. */
    char busy_file[MAX_FILENAME];
    int  busy_write;                /* 1 = escrevendo (PUT/DELETE), 0 = lendo */
} ClientEntry;

static ClientEntry      g_table[MAX_CLIENTS];
static CRITICAL_SECTION g_table_lock;
static int              g_max_clients = MAX_CLIENTS;

/* Informações para o prompt do cliente (escritas só no início do main).    */
static char g_hostname[256];
static char g_display_dir[MAX_PATH];   /* ex.: "/data/" */

/* ======================================================================== */
/*  SESSÃO: estado de UM cliente conectado                                  */
/* ======================================================================== */

/* Um "trabalho" que a thread de controle entrega para a thread de dados. */
typedef struct {
    uint8_t type;                   /* CMD_LS, CMD_GET ou CMD_PUT            */
    FILE   *fp;                     /* arquivo já aberto pela thread de      */
                                    /*   controle (NULL no LS)               */
    char    filename[MAX_FILENAME]; /* nome final do arquivo                 */
    char    tempname[MAX_FILENAME + 8]; /* PUT: arquivo temporário ".part"   */
    int     binary;                 /* modo no momento do pedido             */
} Job;

typedef struct {
    int    slot;                    /* índice desta sessão em g_table        */
    SOCKET ctrl_sock;               /* canal de controle (aceito na 20001)   */
    SOCKET data_sock;               /* canal de dados (aberto por nós)       */
    struct sockaddr_in client_addr; /* endereço do accept()                  */
    char   tag[64];                 /* prefixo dos logs: "ip:porta" ou       */
                                    /*   "usuario@ip:porta" após o login     */

    /* Usados SÓ pela thread de controle: não precisam de lock. */
    int    logged_in;
    char   username[MAX_USERNAME];
    int    binary;                  /* modo atual: 1 = BINARY, 0 = ASCII     */

    HANDLE data_thread;

    /* --- Compartilhados entre thread de controle e thread de dados --- */
    CRITICAL_SECTION lock;          /* protege os campos abaixo              */
    HANDLE job_event;               /* "campainha" da thread de dados        */
    int    running;                 /* 0 = thread de dados deve terminar     */
    int    data_ok;                 /* 1 = canal de dados funcionando        */
    int    has_job;                 /* 1 = há trabalho pendente/em execução  */
    Job    job;
} Session;

/* ======================================================================== */
/*  Funções da tabela de controle                                           */
/*  (todas entram em g_table_lock antes de mexer em g_table)                */
/* ======================================================================== */

/* Conta quantos slots estão em uso. Deve ser chamada COM o lock seguro.    */
static int table_count_locked(void)
{
    int i, n = 0;
    for (i = 0; i < MAX_CLIENTS; i++) {
        if (g_table[i].in_use) n++;
    }
    return n;
}

/* Imprime a tabela de controle (útil para demonstrar o requisito).          */
static void table_print(void)
{
    int i;
    EnterCriticalSection(&g_table_lock);
    safe_printf("  +------+----------------------+-----------------------+\n");
    safe_printf("  | Slot | Login                | Endereço socket       |\n");
    safe_printf("  +------+----------------------+-----------------------+\n");
    for (i = 0; i < MAX_CLIENTS; i++) {
        if (g_table[i].in_use) {
            safe_printf("  | %4d | %-20s | %-21s |\n", i,
                        g_table[i].logged_in ? g_table[i].username : "(sem login)",
                        g_table[i].logged_in ? g_table[i].addr_str : "-");
        }
    }
    safe_printf("  +------+----------------------+-----------------------+\n");
    safe_printf("  Sessões ativas: %d de %d\n", table_count_locked(), g_max_clients);
    LeaveCriticalSection(&g_table_lock);
}

/*
 * Reserva um slot para uma nova conexão. Retorna o índice ou -1 se o
 * servidor já está com o número máximo de sessões.
 *
 * Por que procurar E marcar dentro do MESMO lock? Se fizéssemos "procura"
 * num lock e "marca" em outro, duas threads poderiam achar o mesmo slot
 * livre ao mesmo tempo e as duas o ocupariam (condição de corrida).
 */
static int table_reserve_slot(void)
{
    int i, slot = -1;
    EnterCriticalSection(&g_table_lock);
    if (table_count_locked() < g_max_clients) {
        for (i = 0; i < MAX_CLIENTS; i++) {
            if (!g_table[i].in_use) {
                memset(&g_table[i], 0, sizeof(g_table[i]));
                g_table[i].in_use = 1;
                slot = i;
                break;
            }
        }
    }
    LeaveCriticalSection(&g_table_lock);
    return slot;
}

static void table_release_slot(int slot)
{
    EnterCriticalSection(&g_table_lock);
    memset(&g_table[slot], 0, sizeof(g_table[slot]));   /* in_use = 0 */
    LeaveCriticalSection(&g_table_lock);
}

/*
 * Registra o login: guarda o NOME e o ENDEREÇO SOCKET do cliente.
 * Retorna 0 se deu certo, -1 se já existe alguém logado com esse nome.
 */
static int table_login(int slot, const char *username, const struct sockaddr_in *addr)
{
    int i;
    EnterCriticalSection(&g_table_lock);
    for (i = 0; i < MAX_CLIENTS; i++) {
        if (i != slot && g_table[i].in_use && g_table[i].logged_in &&
            _stricmp(g_table[i].username, username) == 0) {
            LeaveCriticalSection(&g_table_lock);
            return -1;
        }
    }
    snprintf(g_table[slot].username, sizeof(g_table[slot].username), "%s", username);
    g_table[slot].addr = *addr;
    addr_to_string(addr, g_table[slot].addr_str, sizeof(g_table[slot].addr_str));
    g_table[slot].logged_in = 1;
    LeaveCriticalSection(&g_table_lock);
    return 0;
}

/*
 * Confere se o endereço socket de ORIGEM de um comando é o mesmo que foi
 * registrado no LOGIN (IP e porta). Retorna 1 se confere, 0 se não.
 */
static int table_verify_origin(int slot, const struct sockaddr_in *origem)
{
    int ok;
    EnterCriticalSection(&g_table_lock);
    ok = g_table[slot].logged_in &&
         g_table[slot].addr.sin_addr.s_addr == origem->sin_addr.s_addr &&
         g_table[slot].addr.sin_port        == origem->sin_port;
    LeaveCriticalSection(&g_table_lock);
    return ok;
}

/*
 * Marca que este cliente vai usar o arquivo "name". Regras (iguais às de um
 * "leitores/escritor"):
 *   - vários clientes podem LER o mesmo arquivo ao mesmo tempo;
 *   - se alguém está ESCREVENDO/APAGANDO, ninguém mais pode usá-lo;
 *   - se alguém está LENDO, ninguém pode escrever/apagar.
 * Retorna 0 se reservou, -1 se há conflito.
 */
static int file_reserve(int slot, const char *name, int write)
{
    int i;
    EnterCriticalSection(&g_table_lock);
    for (i = 0; i < MAX_CLIENTS; i++) {
        if (i == slot || !g_table[i].in_use || g_table[i].busy_file[0] == '\0') continue;
        /* _stricmp: no Windows "Foto.PNG" e "foto.png" são o MESMO arquivo */
        if (_stricmp(g_table[i].busy_file, name) == 0 &&
            (write || g_table[i].busy_write)) {
            LeaveCriticalSection(&g_table_lock);
            return -1;
        }
    }
    snprintf(g_table[slot].busy_file, sizeof(g_table[slot].busy_file), "%s", name);
    g_table[slot].busy_write = write;
    LeaveCriticalSection(&g_table_lock);
    return 0;
}

static void file_release(int slot)
{
    EnterCriticalSection(&g_table_lock);
    g_table[slot].busy_file[0] = '\0';
    g_table[slot].busy_write = 0;
    LeaveCriticalSection(&g_table_lock);
}

/* ======================================================================== */
/*  Abertura do canal de dados (MODO ATIVO)                                 */
/* ======================================================================== */
static SOCKET open_data_connection(const struct sockaddr_in *client_addr,
                                   unsigned short client_data_port)
{
    SOCKET ds;
    BOOL reuse = TRUE;
    struct sockaddr_in local, remote;

    ds = socket(AF_INET, SOCK_STREAM, IPPROTO_TCP);
    if (ds == INVALID_SOCKET) {
        print_wsa_error("socket (canal de dados)");
        return INVALID_SOCKET;
    }

    /*
     * SO_REUSEADDR: permite que VÁRIOS sockets façam bind na MESMA porta
     * 20000 — um canal de dados por cliente, todos saindo da porta 20000.
     * Funciona porque uma conexão TCP é identificada pelos 4 valores
     *     (IP origem, porta origem, IP destino, porta destino)
     * e cada cliente tem um IP:porta de destino diferente. Sem isso, o
     * segundo cliente receberia o erro 10048 (WSAEADDRINUSE).
     * Precisa ser ligada ANTES do bind().
     */
    if (setsockopt(ds, SOL_SOCKET, SO_REUSEADDR,
                   (const char *)&reuse, sizeof(reuse)) == SOCKET_ERROR) {
        print_wsa_error("setsockopt(SO_REUSEADDR)");
        closesocket(ds);
        return INVALID_SOCKET;
    }
#if defined(SO_REUSEPORT) && (defined(__APPLE__) || defined(__FreeBSD__))
    /* macOS/BSD: para vários sockets na MESMA porta de origem também é
     * preciso SO_REUSEPORT (no Linux e no Windows, SO_REUSEADDR basta). */
    setsockopt(ds, SOL_SOCKET, SO_REUSEPORT, (const char *)&reuse, sizeof(reuse));
#endif

    memset(&local, 0, sizeof(local));
    local.sin_family      = AF_INET;
    local.sin_addr.s_addr = htonl(INADDR_ANY);
    local.sin_port        = htons(DATA_PORT);    /* porta 20000 */

    if (bind(ds, (struct sockaddr *)&local, sizeof(local)) == SOCKET_ERROR) {
        print_wsa_error("bind na porta 20000 (canal de dados)");
        closesocket(ds);
        return INVALID_SOCKET;
    }

    /*
     * Destino: o MESMO IP de onde veio a conexão de controle (sabemos pelo
     * accept), na porta que o cliente informou. Usar o IP do accept, e não
     * um IP "dito" pelo cliente, impede que alguém mande o servidor conectar
     * em outra máquina (o "FTP bounce attack").
     */
    remote          = *client_addr;
    remote.sin_port = htons(client_data_port);

    if (connect(ds, (struct sockaddr *)&remote, sizeof(remote)) == SOCKET_ERROR) {
        print_wsa_error("connect (canal de dados até o cliente)");
        closesocket(ds);
        return INVALID_SOCKET;
    }

    /* Sem isso, um cliente travado no meio de um PUT prenderia a thread. */
    set_recv_timeout(ds, DATA_TIMEOUT_MS);
    return ds;
}

/* ======================================================================== */
/*  THREAD DE DADOS: executa LS, GET e PUT                                  */
/* ======================================================================== */

/*
 * Marca o trabalho como concluído e libera o arquivo na tabela.
 *
 * IMPORTANTE: chamamos isto ANTES de enviar o último pacote (EOF_DATA).
 * Motivo: assim que o cliente recebe o EOF, ele mostra o prompt e o usuário
 * pode digitar outro comando na hora. Se só liberássemos DEPOIS do envio, o
 * novo comando poderia chegar enquanto has_job ainda vale 1, e o servidor
 * responderia "canal ocupado" sem motivo (condição de corrida).
 */
static void finish_job(Session *s)
{
    EnterCriticalSection(&s->lock);
    s->has_job = 0;
    LeaveCriticalSection(&s->lock);
    file_release(s->slot);
}

/* LS: monta a listagem com FindFirstFile/FindNextFile e envia em pacotes. */
static int do_ls(Session *s)
{
    PlatDir *dir;
    char nome[MAX_FILENAME + 1];
    int eh_pasta;
    uint64_t tam_arq;
    char buf[MAX_PAYLOAD];
    char line[MAX_FILENAME + 80];
    char tamanho[40];
    size_t used = 0;
    uint32_t seq = 0;
    int arquivos = 0, pastas = 0;

    /* Todos os itens do diretório atual (que é a pasta data/). "." e ".."
     * já são descartados por plat_dir_next. */
    dir = plat_dir_open();
    if (dir != NULL) {
        while (plat_dir_next(dir, nome, sizeof(nome), &eh_pasta, &tam_arq)) {
            int n;

            if (eh_pasta) {
                n = snprintf(line, sizeof(line), "  <DIR>  %s\n", nome);
                pastas++;
            } else {
                format_bytes(tam_arq, tamanho, sizeof(tamanho));
                n = snprintf(line, sizeof(line), "         %-40s %20s\n", nome, tamanho);
                arquivos++;
            }
            if (n < 0) continue;
            if ((size_t)n >= sizeof(line)) n = (int)sizeof(line) - 1;

            /* Se a linha não cabe no pacote atual, envia o pacote e começa outro.
             * Assim nenhuma linha fica "partida" entre dois pacotes. */
            if (used + (size_t)n > sizeof(buf)) {
                if (send_packet(s->data_sock, seq++, CMD_FILE_DATA, buf, (uint32_t)used) != 0) {
                    plat_dir_close(dir);
                    finish_job(s);
                    return -1;
                }
                used = 0;
            }
            memcpy(buf + used, line, (size_t)n);
            used += (size_t)n;
        }
        plat_dir_close(dir);   /* libera os recursos da listagem */
    }

    /* Rodapé com o resumo. */
    {
        int n = snprintf(line, sizeof(line), "  %d arquivo(s), %d pasta(s)\n", arquivos, pastas);
        if (used + (size_t)n > sizeof(buf)) {
            if (send_packet(s->data_sock, seq++, CMD_FILE_DATA, buf, (uint32_t)used) != 0) {
                finish_job(s);
                return -1;
            }
            used = 0;
        }
        memcpy(buf + used, line, (size_t)n);
        used += (size_t)n;
    }

    if (send_packet(s->data_sock, seq++, CMD_FILE_DATA, buf, (uint32_t)used) != 0) {
        finish_job(s);
        return -1;
    }

    finish_job(s);
    if (send_text(s->data_sock, seq, CMD_EOF_DATA, STATUS_OK) != 0) return -1;
    safe_printf("[%s] LS enviado (%d arquivo(s), %d pasta(s)).\n", s->tag, arquivos, pastas);
    return 0;
}

/* GET: lê o arquivo em blocos de até 4096 bytes e envia cada bloco. */
static int do_get(Session *s, Job *job)
{
    char buf[MAX_PAYLOAD];
    uint32_t seq = 0;
    uint64_t total = 0;
    size_t n;
    int erro_leitura;
    DWORD t0 = GetTickCount();
    char tamanho[40];

    while ((n = fread(buf, 1, sizeof(buf), job->fp)) > 0) {
        if (send_packet(s->data_sock, seq++, CMD_FILE_DATA, buf, (uint32_t)n) != 0) {
            print_wsa_error("envio de dados (GET)");
            fclose(job->fp);
            finish_job(s);
            return -1;   /* canal de dados quebrou */
        }
        total += n;
    }
    /* fread devolve 0 tanto no fim do arquivo quanto em erro: ferror diferencia */
    erro_leitura = ferror(job->fp);
    fclose(job->fp);

    finish_job(s);
    if (send_text(s->data_sock, seq, CMD_EOF_DATA,
                  erro_leitura ? "ERRO: falha ao ler o arquivo no servidor." : STATUS_OK) != 0) {
        return -1;
    }

    format_bytes(total, tamanho, sizeof(tamanho));
    safe_printf("[%s] GET '%s' concluído: %s em %u pacote(s), %.2f s, modo %s.\n",
                s->tag, job->filename, tamanho, (unsigned)seq,
                (GetTickCount() - t0) / 1000.0, job->binary ? "BINARY" : "ASCII");
    return 0;
}

/*
 * PUT: recebe pacotes FILE_DATA até o EOF_DATA, gravando num arquivo
 * temporário "<nome>.part". Só no fim, se tudo deu certo, renomeia para o
 * nome final. Vantagem: se a transferência falhar no meio, o arquivo antigo
 * com o mesmo nome (se existia) NÃO é destruído por um arquivo pela metade.
 */
static int do_put(Session *s, Job *job)
{
    Packet pkt;
    uint32_t expected = 0;
    uint64_t total = 0;
    int erro_gravacao = 0;
    char status_cliente[128] = "";
    unsigned long codigo_erro = 0;
    char resposta[MAX_FILENAME + 128];
    char tamanho[40];
    DWORD t0 = GetTickCount();

    for (;;) {
        int r = recv_packet(s->data_sock, &pkt);
        if (r <= 0) {
            /* conexão caiu ou timeout no meio do arquivo: descarta o .part */
            safe_printf("[%s] PUT '%s' interrompido: canal de dados perdido.\n",
                        s->tag, job->filename);
            fclose(job->fp);
            remove(job->tempname);
            finish_job(s);
            return -1;
        }
        if (pkt.seq != expected) {
            safe_printf("[%s] Aviso: esperava seq=%u, chegou seq=%u\n", s->tag,
                        (unsigned)expected, (unsigned)pkt.seq);
        }
        expected = pkt.seq + 1;

        if (pkt.cmd == CMD_FILE_DATA) {
            /*
             * Se a gravação falhar (disco cheio...), NÃO paramos de ler:
             * continuamos consumindo os pacotes até o EOF. Se parássemos,
             * o resto do arquivo ficaria "sobrando" no canal e seria lido
             * como se fosse a resposta do próximo comando: os dois lados
             * perderiam a sincronia do protocolo.
             */
            if (!erro_gravacao && fwrite(pkt.payload, 1, pkt.len, job->fp) != pkt.len) {
                erro_gravacao = 1;
            }
            total += pkt.len;
        } else if (pkt.cmd == CMD_EOF_DATA) {
            snprintf(status_cliente, sizeof(status_cliente), "%s", pkt.payload);
            break;
        } else {
            safe_printf("[%s] PUT: pacote inesperado (%s). Abortando.\n", s->tag, cmd_name(pkt.cmd));
            fclose(job->fp);
            remove(job->tempname);
            finish_job(s);
            return -1;
        }
    }

    /* fclose também pode falhar (é nele que os últimos dados vão pro disco) */
    if (fclose(job->fp) != 0) erro_gravacao = 1;

    format_bytes(total, tamanho, sizeof(tamanho));
    if (strncmp(status_cliente, STATUS_OK, strlen(STATUS_OK)) != 0) {
        remove(job->tempname);
        snprintf(resposta, sizeof(resposta), "ERRO: envio cancelado pelo cliente (%s).", status_cliente);
    } else if (erro_gravacao) {
        remove(job->tempname);
        snprintf(resposta, sizeof(resposta), "ERRO: falha ao gravar no servidor (disco cheio?).");
    } else if ((codigo_erro = plat_replace_file(job->tempname, job->filename)) != 0) {
        /* Renomeia e substitui o antigo (Windows: MoveFileEx com REPLACE_EXISTING;
         * Linux/macOS: rename). */
        remove(job->tempname);
        snprintf(resposta, sizeof(resposta),
                 "ERRO: não foi possível salvar '%s' (código %lu).",
                 job->filename, codigo_erro);
    } else {
        snprintf(resposta, sizeof(resposta), "OK: '%s' gravado no servidor (%s).",
                 job->filename, tamanho);
    }

    safe_printf("[%s] PUT '%s': %s (%.2f s, modo %s)\n", s->tag, job->filename, resposta,
                (GetTickCount() - t0) / 1000.0, job->binary ? "BINARY" : "ASCII");

    /* Confirmação final para o cliente, também pelo canal de dados. */
    finish_job(s);
    if (send_text(s->data_sock, expected, CMD_EOF_DATA, resposta) != 0) return -1;
    return 0;
}

static unsigned __stdcall data_thread_func(void *arg)
{
    Session *s = (Session *)arg;
    Job job;
    int r;

    for (;;) {
        /* Dorme SEM gastar CPU até a thread de controle chamar SetEvent. */
        WaitForSingleObject(s->job_event, INFINITE);

        /* ---- seção crítica: pega o trabalho da "caixa" ---------------- */
        EnterCriticalSection(&s->lock);
        if (!s->running) {
            LeaveCriticalSection(&s->lock);
            break;
        }
        if (!s->has_job) {
            LeaveCriticalSection(&s->lock);
            continue;
        }
        /*
         * COPIAMOS o trabalho e saímos logo do lock: a transferência pode
         * demorar, e a thread de controle não deve ficar travada esperando.
         * Regra geral: segure um lock pelo MENOR tempo possível.
         */
        job = s->job;
        LeaveCriticalSection(&s->lock);
        /* ---- fim da seção crítica ------------------------------------- */

        switch (job.type) {
        case CMD_LS:  r = do_ls(s);       break;
        case CMD_GET: r = do_get(s, &job); break;
        case CMD_PUT: r = do_put(s, &job); break;
        default:      r = 0;              break;
        }

        if (r != 0) {
            /* Canal de dados quebrado: marca e encerra a thread de dados.
             * A sessão continua (o cliente ainda pode dar DELETE, QUIT...). */
            EnterCriticalSection(&s->lock);
            s->data_ok = 0;
            LeaveCriticalSection(&s->lock);
            safe_printf("[%s] Canal de dados perdido.\n", s->tag);
            break;
        }
    }
    return 0;
}

/*
 * Entrega um trabalho à thread de dados.
 * Retorna 0 = entregue, -1 = canal ocupado, -2 = canal de dados indisponível.
 */
static int post_job(Session *s, const Job *job)
{
    EnterCriticalSection(&s->lock);
    if (!s->data_ok) {
        LeaveCriticalSection(&s->lock);
        return -2;
    }
    if (s->has_job) {
        LeaveCriticalSection(&s->lock);
        return -1;
    }
    s->job = *job;
    s->has_job = 1;
    LeaveCriticalSection(&s->lock);

    SetEvent(s->job_event);   /* "toca a campainha" */
    return 0;
}

static void reply_post_error(Session *s, uint32_t seq, int code)
{
    send_text(s->ctrl_sock, seq, CMD_ERROR,
              code == -1 ? "Canal de dados ocupado, tente novamente."
                         : "Canal de dados não estabelecido ou perdido.");
}

/* ======================================================================== */
/*  Tratamento dos comandos (thread de CONTROLE)                            */
/* ======================================================================== */

static void handle_login(Session *s, const Packet *req)
{
    struct sockaddr_in origem;
    plat_socklen_t len = sizeof(origem);
    char msg[MAX_PAYLOAD];

    if (s->logged_in) {
        send_text(s->ctrl_sock, req->seq, CMD_ERROR, "Você já fez login.");
        return;
    }
    if (!is_valid_username(req->payload)) {
        send_text(s->ctrl_sock, req->seq, CMD_ERROR,
                  "Nome de usuário inválido (use 1 a 31 letras, números, '.', '-' ou '_').");
        return;
    }

    /*
     * Requisito: "guardar o endereço socket do cliente quando receber a
     * mensagem de requisição de login". getpeername() devolve o endereço
     * (IP:porta) do OUTRO lado da conexão por onde esta mensagem chegou.
     */
    if (getpeername(s->ctrl_sock, (struct sockaddr *)&origem, &len) == SOCKET_ERROR) {
        print_wsa_error("getpeername (login)");
        send_text(s->ctrl_sock, req->seq, CMD_ERROR, "Erro interno no login.");
        return;
    }

    if (table_login(s->slot, req->payload, &origem) != 0) {
        safe_printf("[%s] LOGIN recusado: usuário '%s' já está conectado.\n", s->tag, req->payload);
        send_text(s->ctrl_sock, req->seq, CMD_ERROR, "Este usuário já está conectado.");
        return;
    }

    s->logged_in = 1;
    snprintf(s->username, sizeof(s->username), "%s", req->payload);
    {
        char a[32];
        addr_to_string(&origem, a, sizeof(a));
        snprintf(s->tag, sizeof(s->tag), "%s@%s", s->username, a);
    }

    safe_printf("[%s] LOGIN aceito. Tabela de controle atualizada:\n", s->tag);
    table_print();

    /*
     * Resposta no formato "maquina|diretorio|mensagem". O cliente usa as
     * duas primeiras partes para montar o prompt "maquina:/data/>".
     */
    snprintf(msg, sizeof(msg), "%s|%s|Bem-vindo, %s! Modo de transferência atual: %s.",
             g_hostname, g_display_dir, s->username, s->binary ? "BINARY" : "ASCII");
    send_text(s->ctrl_sock, req->seq, CMD_OK, msg);
}

static void handle_port(Session *s, const Packet *req)
{
    unsigned long port;
    char *fim;
    char msg[128];
    SOCKET ds;

    if (s->data_sock != INVALID_SOCKET) {
        send_text(s->ctrl_sock, req->seq, CMD_ERROR, "Canal de dados já estabelecido.");
        return;
    }

    port = strtoul(req->payload, &fim, 10);
    if (fim == req->payload || *fim != '\0' || port == 0 || port > 65535) {
        send_text(s->ctrl_sock, req->seq, CMD_ERROR, "Porta de dados inválida.");
        return;
    }

    safe_printf("[%s] Abrindo canal de dados: porta local %d -> %s:%lu ...\n",
                s->tag, DATA_PORT, inet_ntoa(s->client_addr.sin_addr), port);

    ds = open_data_connection(&s->client_addr, (unsigned short)port);
    if (ds == INVALID_SOCKET) {
        safe_printf("[%s] FALHA ao estabelecer a conexão de dados.\n", s->tag);
        snprintf(msg, sizeof(msg),
                 "Falha ao estabelecer conexão de dados com a porta %lu.", port);
        send_text(s->ctrl_sock, req->seq, CMD_ERROR, msg);
        return;
    }

    s->data_sock = ds;
    s->running   = 1;
    s->data_ok   = 1;
    s->data_thread = (HANDLE)_beginthreadex(NULL, 0, data_thread_func, s, 0, NULL);
    if (s->data_thread == NULL) {
        safe_printf("[%s] ERRO ao criar a thread de dados.\n", s->tag);
        closesocket(s->data_sock);
        s->data_sock = INVALID_SOCKET;
        s->data_ok = 0;
        send_text(s->ctrl_sock, req->seq, CMD_ERROR, "Erro interno no servidor.");
        return;
    }

    safe_printf("[%s] Conexão de dados estabelecida com SUCESSO.\n", s->tag);
    send_text(s->ctrl_sock, req->seq, CMD_OK, "Conexão de dados estabelecida com sucesso.");
}

static void handle_ls(Session *s, const Packet *req)
{
    Job job;
    int r;

    memset(&job, 0, sizeof(job));
    job.type = CMD_LS;
    r = post_job(s, &job);
    if (r != 0) {
        reply_post_error(s, req->seq, r);
        return;
    }
    send_text(s->ctrl_sock, req->seq, CMD_OK, "Enviando listagem pelo canal de dados.");
}

static void handle_get(Session *s, const Packet *req)
{
    Job job;
    PlatFileInfo info;
    char msg[MAX_FILENAME + 128];
    char tamanho[40];
    int r;

    if (!is_valid_filename(req->payload)) {
        send_text(s->ctrl_sock, req->seq, CMD_ERROR, "Nome de arquivo inválido.");
        return;
    }
    /* plat_stat: diz se existe, se é pasta e qual o tamanho */
    if (plat_stat(req->payload, &info) != 0) {
        send_text(s->ctrl_sock, req->seq, CMD_ERROR, "Arquivo não encontrado.");
        return;
    }
    if (info.is_dir) {
        send_text(s->ctrl_sock, req->seq, CMD_ERROR, "Isso é uma pasta, não um arquivo.");
        return;
    }
    if (file_reserve(s->slot, req->payload, 0) != 0) {
        send_text(s->ctrl_sock, req->seq, CMD_ERROR,
                  "Arquivo em uso: outro usuário está enviando ou apagando este arquivo.");
        return;
    }

    memset(&job, 0, sizeof(job));
    job.type   = CMD_GET;
    job.binary = s->binary;
    snprintf(job.filename, sizeof(job.filename), "%s", req->payload);

    /*
     * ASCII x BINARY na prática:
     *  - "rb" (binário): os bytes são lidos EXATAMENTE como estão no disco.
     *  - "r"  (texto)  : no Windows, a biblioteca C converte "\r\n" em "\n"
     *    ao ler, e PARA de ler no caractere 0x1A (Ctrl+Z, marca antiga de
     *    fim de arquivo). Ótimo para .txt, desastroso para .png ou .exe.
     */
    job.fp = fopen(job.filename, job.binary ? "rb" : "r");
    if (job.fp == NULL) {
        file_release(s->slot);
        send_text(s->ctrl_sock, req->seq, CMD_ERROR, "Não foi possível abrir o arquivo.");
        return;
    }

    r = post_job(s, &job);
    if (r != 0) {
        fclose(job.fp);
        file_release(s->slot);
        reply_post_error(s, req->seq, r);
        return;
    }

    format_bytes(info.size, tamanho, sizeof(tamanho));
    snprintf(msg, sizeof(msg), "Enviando '%s' (%s no disco) em modo %s.",
             job.filename, tamanho, job.binary ? "BINARY" : "ASCII");
    send_text(s->ctrl_sock, req->seq, CMD_OK, msg);
}

static void handle_put(Session *s, const Packet *req)
{
    Job job;
    PlatFileInfo info;
    char msg[MAX_FILENAME + 128];
    int r;

    if (!is_valid_filename(req->payload)) {
        send_text(s->ctrl_sock, req->seq, CMD_ERROR, "Nome de arquivo inválido.");
        return;
    }
    if (plat_stat(req->payload, &info) == 0 && info.is_dir) {
        send_text(s->ctrl_sock, req->seq, CMD_ERROR, "Já existe uma pasta com esse nome.");
        return;
    }
    if (file_reserve(s->slot, req->payload, 1) != 0) {
        send_text(s->ctrl_sock, req->seq, CMD_ERROR,
                  "Arquivo em uso por outro usuário. Tente mais tarde.");
        return;
    }

    memset(&job, 0, sizeof(job));
    job.type   = CMD_PUT;
    job.binary = s->binary;
    snprintf(job.filename, sizeof(job.filename), "%s", req->payload);
    snprintf(job.tempname, sizeof(job.tempname), "%s.part", req->payload);

    /* "wb" grava os bytes exatos; "w" converte "\n" em "\r\n" ao gravar. */
    job.fp = fopen(job.tempname, job.binary ? "wb" : "w");
    if (job.fp == NULL) {
        file_release(s->slot);
        send_text(s->ctrl_sock, req->seq, CMD_ERROR, "Não foi possível criar o arquivo no servidor.");
        return;
    }

    r = post_job(s, &job);
    if (r != 0) {
        fclose(job.fp);
        remove(job.tempname);
        file_release(s->slot);
        reply_post_error(s, req->seq, r);
        return;
    }

    snprintf(msg, sizeof(msg), "Pronto para receber '%s' em modo %s.",
             job.filename, job.binary ? "BINARY" : "ASCII");
    send_text(s->ctrl_sock, req->seq, CMD_OK, msg);
}

static void handle_delete(Session *s, const Packet *req)
{
    int kind = PLAT_DEL_OTHER;
    unsigned long err = 0;
    char msg[MAX_FILENAME + 64];

    if (!is_valid_filename(req->payload)) {
        send_text(s->ctrl_sock, req->seq, CMD_ERROR, "Nome de arquivo inválido.");
        return;
    }
    /* Apagar = "escrever": não pode haver ninguém usando o arquivo. */
    if (file_reserve(s->slot, req->payload, 1) != 0) {
        send_text(s->ctrl_sock, req->seq, CMD_ERROR, "Arquivo em uso por outro usuário.");
        return;
    }

    if (plat_delete_file(req->payload, &kind, &err) == 0) {
        file_release(s->slot);
        safe_printf("[%s] DELETE '%s' concluído.\n", s->tag, req->payload);
        snprintf(msg, sizeof(msg), "Arquivo '%s' apagado.", req->payload);
        send_text(s->ctrl_sock, req->seq, CMD_OK, msg);
        return;
    }

    /* plat_delete_file já classificou o erro de ARQUIVO (não é erro de socket). */
    file_release(s->slot);
    switch (kind) {
    case PLAT_DEL_NOTFOUND:
        send_text(s->ctrl_sock, req->seq, CMD_ERROR, "Arquivo não encontrado.");
        break;
    case PLAT_DEL_DENIED:
        send_text(s->ctrl_sock, req->seq, CMD_ERROR,
                  "Acesso negado (é uma pasta ou arquivo somente leitura).");
        break;
    case PLAT_DEL_BUSY:
        send_text(s->ctrl_sock, req->seq, CMD_ERROR, "Arquivo aberto por outro programa.");
        break;
    default:
        snprintf(msg, sizeof(msg), "Não foi possível apagar (código %lu).", err);
        send_text(s->ctrl_sock, req->seq, CMD_ERROR, msg);
        break;
    }
}

static void handle_mode(Session *s, const Packet *req, int binary)
{
    /*
     * O modo fica guardado na sessão e é COPIADO para cada Job. Assim, se o
     * usuário trocar o modo, isso vale para as próximas transferências.
     */
    s->binary = binary;
    safe_printf("[%s] Modo de transferência: %s\n", s->tag, binary ? "BINARY" : "ASCII");
    send_text(s->ctrl_sock, req->seq, CMD_OK,
              binary ? "Modo BINARY: bytes transferidos exatamente como estão (fopen \"rb\"/\"wb\")."
                     : "Modo ASCII: arquivo tratado como texto (fopen \"r\"/\"w\").");
}

/* ======================================================================== */
/*  Encerramento de uma sessão                                              */
/* ======================================================================== */
static void end_session(Session *s)
{
    /* 1) Avisa a thread de dados que é hora de parar e a acorda. */
    EnterCriticalSection(&s->lock);
    s->running = 0;
    LeaveCriticalSection(&s->lock);
    SetEvent(s->job_event);

    /*
     * 2) shutdown() destrava a thread de dados se ela estiver presa num
     *    send()/recv(). Não usamos closesocket aqui porque a thread de dados
     *    ainda pode estar usando o socket; fechar um socket "debaixo" de
     *    outra thread é perigoso. Só fechamos depois que ela terminar.
     */
    if (s->data_sock != INVALID_SOCKET) {
        shutdown(s->data_sock, SD_BOTH);
    }

    /* 3) Espera a thread de dados terminar de verdade. */
    if (s->data_thread != NULL) {
        WaitForSingleObject(s->data_thread, INFINITE);
        CloseHandle(s->data_thread);
    }

    /* 4) Um trabalho que ficou na caixa sem ser executado: libera o arquivo. */
    if (s->has_job && s->job.fp != NULL) {
        fclose(s->job.fp);
        if (s->job.type == CMD_PUT) remove(s->job.tempname);
    }

    /* 5) Ninguém mais usa nada: libera tudo e tira o cliente da tabela. */
    if (s->data_sock != INVALID_SOCKET) closesocket(s->data_sock);
    closesocket(s->ctrl_sock);
    CloseHandle(s->job_event);
    DeleteCriticalSection(&s->lock);

    table_release_slot(s->slot);
    safe_printf("[%s] Sessão encerrada. Tabela de controle:\n", s->tag);
    table_print();
    free(s);
}

/* ======================================================================== */
/*  THREAD DE CONTROLE (uma por cliente)                                    */
/* ======================================================================== */
static unsigned __stdcall control_thread_func(void *arg)
{
    Session *s = (Session *)arg;
    Packet req;
    char msg[512];
    int ativo = 1;

    safe_printf("[%s] Conexão de controle estabelecida com sucesso.\n", s->tag);

    /* Mensagem de boas-vindas (como o "220" do FTP real). */
    snprintf(msg, sizeof(msg), "Servidor FTP em %s. Faça login.", g_hostname);
    if (send_text(s->ctrl_sock, 0, CMD_OK, msg) != 0) {
        ativo = 0;
    }

    while (ativo) {
        struct sockaddr_in origem;
        plat_socklen_t olen = sizeof(origem);
        int r = recv_packet(s->ctrl_sock, &req);

        if (r == 0) {
            safe_printf("[%s] Cliente fechou a conexão.\n", s->tag);
            break;
        }
        if (r < 0) {
            safe_printf("[%s] Conexão de controle perdida.\n", s->tag);
            break;
        }

        safe_printf("[%s] Recebido %s%s%s (seq=%u)\n", s->tag, cmd_name(req.cmd),
                    req.len ? " " : "", req.len ? req.payload : "", (unsigned)req.seq);

        /* LOGIN é o único comando aceito antes de estar logado (além de QUIT). */
        if (req.cmd == CMD_LOGIN) {
            handle_login(s, &req);
            continue;
        }
        if (!s->logged_in) {
            if (req.cmd == CMD_QUIT) {
                send_text(s->ctrl_sock, req.seq, CMD_OK, "Até logo!");
                break;
            }
            send_text(s->ctrl_sock, req.seq, CMD_ERROR, "Faça LOGIN primeiro.");
            continue;
        }

        /*
         * Requisito: verificar, para CADA comando, o endereço socket de
         * origem. Comparamos o IP:porta de onde o comando chegou com o
         * que foi registrado na tabela durante o LOGIN.
         *
         * Observação para a apresentação: num socket TCP conectado o
         * endereço do outro lado não muda, então aqui a verificação sempre
         * confere. Ela é uma defesa extra (e seria ESSENCIAL num protocolo
         * sobre UDP, onde cada datagrama pode vir de qualquer lugar).
         */
        if (getpeername(s->ctrl_sock, (struct sockaddr *)&origem, &olen) == SOCKET_ERROR ||
            !table_verify_origin(s->slot, &origem)) {
            safe_printf("[%s] Endereço de origem NÃO confere com a tabela! Encerrando.\n", s->tag);
            send_text(s->ctrl_sock, req.seq, CMD_ERROR,
                      "Endereço de origem não confere com o registrado no login.");
            break;
        }

        switch (req.cmd) {
        case CMD_PORT:   handle_port(s, &req);      break;
        case CMD_LS:     handle_ls(s, &req);        break;
        case CMD_GET:    handle_get(s, &req);       break;
        case CMD_PUT:    handle_put(s, &req);       break;
        case CMD_DELETE: handle_delete(s, &req);    break;
        case CMD_BIN:    handle_mode(s, &req, 1);   break;
        case CMD_ASCII:  handle_mode(s, &req, 0);   break;
        case CMD_QUIT:
            snprintf(msg, sizeof(msg), "Até logo, %s!", s->username);
            send_text(s->ctrl_sock, req.seq, CMD_OK, msg);
            ativo = 0;
            break;
        default:
            send_text(s->ctrl_sock, req.seq, CMD_ERROR, "Comando desconhecido.");
            break;
        }
    }

    end_session(s);
    return 0;
}

/* ======================================================================== */
/*  Preparação da pasta data/                                               */
/* ======================================================================== */

/*
 * Muda o diretório de trabalho para a pasta "data" que fica AO LADO do
 * server.exe. Usamos o caminho do executável (GetModuleFileName), e não o
 * diretório de onde o usuário rodou o comando, para que o servidor funcione
 * tanto com "server.exe" (dentro de server\) quanto com "server\server.exe"
 * (de dentro de projeto\).
 *
 * Depois disso, todo fopen/DeleteFile/FindFirstFile com nome "simples"
 * acontece dentro de data/. Como is_valid_filename() proíbe caminhos, o
 * cliente não consegue sair dessa pasta.
 */
static int setup_data_dir(void)
{
    char path[MAX_PATH];
    char cwd[MAX_PATH];
    char *sep;
    size_t n = plat_exe_path(path, sizeof(path));

    if (n == 0) path[0] = '\0';   /* sem o caminho do executável: usa a pasta atual */

    /* corta o nome do .exe, deixando só a pasta (aceita \ e /) */
    sep = strrchr(path, '\\');
    if (sep == NULL || (strrchr(path, '/') != NULL && strrchr(path, '/') > sep)) sep = strrchr(path, '/');
    if (sep != NULL) sep[1] = '\0';
    else path[0] = '\0';

    if (strlen(path) + 5 >= sizeof(path)) return -1;
    strcat(path, "data");

    plat_mkdir(path);   /* cria se não existir (se já existe, ok) */

    if (plat_chdir(path) != 0) {
        safe_printf("[ERRO] Não foi possível entrar na pasta %s\n", path);
        return -1;
    }

    /* _getcwd: confirma o diretório atual (caminho completo). */
    if (plat_getcwd(cwd, sizeof(cwd)) == NULL) return -1;

    /*
     * Para o cliente mostramos só o NOME da pasta exposta ("/data/"), e não
     * o caminho completo do disco (C:\Users\...): o cliente não precisa
     * saber onde o servidor guarda os arquivos (servidores FTP reais também
     * mostram caminhos "virtuais").
     */
    {
        const char *base = cwd;
        const char *p;
        for (p = cwd; *p; p++) {
            if ((*p == '\\' || *p == '/') && p[1] != '\0') base = p + 1;
        }
        snprintf(g_display_dir, sizeof(g_display_dir), "/%s/", base);
    }

    safe_printf(" Diretório exposto: %s  (mostrado como %s)\n", cwd, g_display_dir);
    return 0;
}

/* ======================================================================== */
/*  main                                                                    */
/* ======================================================================== */
int main(int argc, char *argv[])
{
    SOCKET listen_sock;
    struct sockaddr_in addr;

    console_init();

    /* Limite de clientes configurável (útil para testar a recusa com 2). */
    if (argc > 1) {
        int n = atoi(argv[1]);
        if (n < MIN_CLIENTS || n > MAX_CLIENTS) {
            safe_printf("[aviso] max_clientes deve estar entre %d e %d. Usando %d.\n",
                        MIN_CLIENTS, MAX_CLIENTS, MAX_CLIENTS);
            n = MAX_CLIENTS;
        }
        g_max_clients = n;
    }

    if (net_init() != 0) {
        return 1;
    }
    InitializeCriticalSection(&g_table_lock);

    /* gethostname: nome desta máquina, usado no prompt do cliente. */
    if (gethostname(g_hostname, sizeof(g_hostname)) == SOCKET_ERROR) {
        print_wsa_error("gethostname");
        snprintf(g_hostname, sizeof(g_hostname), "servidor");
    }

    safe_printf("==========================================================\n");
    safe_printf(" Servidor FTP - modo ATIVO - máquina '%s'\n", g_hostname);
    if (setup_data_dir() != 0) {
        net_cleanup();
        return 1;
    }

    listen_sock = socket(AF_INET, SOCK_STREAM, IPPROTO_TCP);
    if (listen_sock == INVALID_SOCKET) {
        print_wsa_error("socket (escuta)");
        net_cleanup();
        return 1;
    }

    /*
     * Na porta de escuta NÃO usamos SO_REUSEADDR: no Windows essa opção
     * deixaria um SEGUNDO servidor "roubar" a porta 20001 de um que já está
     * rodando. Sem ela, o segundo recebe o erro 10048, que é o correto.
     */
#ifndef _WIN32
    /*
     * Linux/macOS: DIFERENTE do Windows. Depois que clientes se desconectam,
     * o sistema mantém a porta 20001 em TIME_WAIT por ~60 s e, sem
     * SO_REUSEADDR, reiniciar o servidor nesse intervalo falha com "porta em
     * uso". Aqui a opção é segura: no Linux/macOS ela NÃO deixa um segundo
     * servidor entrar na porta enquanto OUTRO ainda estiver escutando nela
     * (o bind continua falhando, como queremos).
     */
    {
        int reuse_listen = 1;
        setsockopt(listen_sock, SOL_SOCKET, SO_REUSEADDR,
                   (const char *)&reuse_listen, sizeof(reuse_listen));
    }
#endif

    memset(&addr, 0, sizeof(addr));
    addr.sin_family      = AF_INET;
    addr.sin_addr.s_addr = htonl(INADDR_ANY);
    addr.sin_port        = htons(CONTROL_PORT);

    if (bind(listen_sock, (struct sockaddr *)&addr, sizeof(addr)) == SOCKET_ERROR) {
        print_wsa_error("bind na porta 20001 (já existe um servidor aberto?)");
        closesocket(listen_sock);
        net_cleanup();
        return 1;
    }
    if (listen(listen_sock, SOMAXCONN) == SOCKET_ERROR) {
        print_wsa_error("listen");
        closesocket(listen_sock);
        net_cleanup();
        return 1;
    }

    safe_printf(" Controle: escutando na porta %d/TCP\n", CONTROL_PORT);
    safe_printf(" Dados   : conexões abertas a partir da porta %d/TCP\n", DATA_PORT);
    safe_printf(" Limite  : %d sessões simultâneas\n", g_max_clients);
    safe_printf(" Pressione Ctrl+C para encerrar.\n");
    safe_printf("==========================================================\n");

    for (;;) {
        struct sockaddr_in caddr;
        plat_socklen_t caddr_len = sizeof(caddr);
        char caddr_str[32];
        SOCKET cs;
        Session *s;
        HANDLE h;
        int slot;

        cs = accept(listen_sock, (struct sockaddr *)&caddr, &caddr_len);
        if (cs == INVALID_SOCKET) {
            print_wsa_error("accept");
            continue;
        }
        addr_to_string(&caddr, caddr_str, sizeof(caddr_str));

        /* ---- Limite de sessões simultâneas ---------------------------- */
        slot = table_reserve_slot();
        if (slot < 0) {
            safe_printf("[servidor] Número de usuários excedido (%d/%d): conexão de %s recusada.\n",
                        g_max_clients, g_max_clients, caddr_str);
            send_text(cs, 0, CMD_ERROR, "Número de usuários excedido");
            /*
             * shutdown(SD_SEND) antes do closesocket: encerramento "educado"
             * (envia FIN). Garante que a mensagem acima chegue ao cliente
             * antes de a conexão ser fechada.
             */
            shutdown(cs, SD_SEND);
            closesocket(cs);
            continue;
        }

        /*
         * A sessão vai no HEAP (calloc) porque precisa continuar existindo
         * depois que o laço voltar para o accept(). Quem dá free() é a
         * própria thread de controle, no fim. calloc zera tudo.
         */
        s = (Session *)calloc(1, sizeof(Session));
        if (s == NULL) {
            safe_printf("[ERRO] Sem memória para nova sessão.\n");
            table_release_slot(slot);
            closesocket(cs);
            continue;
        }
        s->slot        = slot;
        s->ctrl_sock   = cs;
        s->data_sock   = INVALID_SOCKET;
        s->client_addr = caddr;
        s->binary      = 1;   /* padrão: BINARY (ver explicação na entrega) */
        snprintf(s->tag, sizeof(s->tag), "%s", caddr_str);
        InitializeCriticalSection(&s->lock);
        s->job_event = CreateEvent(NULL, FALSE, FALSE, NULL);   /* auto-reset */

        h = (HANDLE)_beginthreadex(NULL, 0, control_thread_func, s, 0, NULL);
        if (h == NULL) {
            safe_printf("[ERRO] Não foi possível criar thread para %s\n", caddr_str);
            closesocket(cs);
            CloseHandle(s->job_event);
            DeleteCriticalSection(&s->lock);
            table_release_slot(slot);
            free(s);
            continue;
        }
        CloseHandle(h);   /* não vamos esperar por ela: a thread se encerra sozinha */
    }

    /* (Inalcançável: o servidor roda até Ctrl+C.) */
    closesocket(listen_sock);
    DeleteCriticalSection(&g_table_lock);
    net_cleanup();
    console_cleanup();
    return 0;
}
