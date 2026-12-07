/* *  client/client.c  —  Cliente FTP (protocolo próprio), MODO ATIVO
 * ----------------------------------------------------------------------------
 *  Uso:  client.exe [ip_ou_nome_do_servidor] [usuario]
 *        (padrões: 127.0.0.1; o usuário é perguntado se não for informado)
 *
 *  Sequência de início:
 *   1. Cria um socket de ESCUTA para o canal de dados com bind na porta 0
 *      ("SO, escolha uma porta livre") e descobre a porta com getsockname().
 *      Assim vários clientes podem rodar na MESMA máquina, cada um com sua
 *      porta de dados.
 *   2. Conecta na porta 20001 do servidor e lê a mensagem de boas-vindas
 *      (ou "Número de usuários excedido").
 *   3. Inicia a THREAD DE DADOS (fica esperando o servidor conectar).
 *   4. LOGIN <usuario>  -> o servidor responde com máquina e diretório,
 *      usados no prompt "maquina:/data/>".
 *   5. PORT <porta>     -> o servidor CONECTA até nós (modo ativo).
 *   6. Laço de comandos: LS, GET, PUT, DELETE, BIN, ASCII, QUIT, HELP.
 *
 *  Threads do cliente:
 *    - thread principal = COMANDOS / controle / respostas
 *    - thread de dados  = TRANSFERÊNCIAS (recebe LS/GET, envia PUT)
 *
 *  Elas conversam por uma "caixa de trabalho" (g_job), protegida por um
 *  CRITICAL_SECTION, e por dois eventos: g_job_event ("tem trabalho") e
 *  g_transfer_done ("terminei, o resultado está em g_result_msg"). */

#include "protocol.h"   /* SEMPRE primeiro (ver comentário em protocol.h) */

#include <stdarg.h>     /* va_list (set_result) */
#include <stdio.h>
#include <stdlib.h>
#include <string.h>

/*  Estado global do cliente  */

/* Um trabalho para a thread de dados. */
typedef struct {
    uint8_t type;                    /* CMD_LS, CMD_GET ou CMD_PUT          */
    FILE   *fp;                      /* PUT: arquivo local já aberto        */
    char    filename[MAX_FILENAME];
    int     binary;                  /* modo no momento do pedido           */
} ClientJob;

/* Compartilhados entre as duas threads: SEMPRE acessar com g_lock */
static CRITICAL_SECTION g_lock;
static SOCKET    g_listen = INVALID_SOCKET;  /* escuta do canal de dados   */
static SOCKET    g_data   = INVALID_SOCKET;  /* canal de dados conectado   */
static int       g_running    = 1;           /* 0 = thread de dados termina*/
static int       g_data_alive = 0;           /* 1 = canal de dados OK      */
static int       g_has_job    = 0;
static ClientJob g_job;
static int       g_result_ok;                /* resultado do último trabalho*/
static char      g_result_msg[MAX_FILENAME + 256];

/* Eventos de sincronização */
static HANDLE g_data_ready;      /* manual-reset: canal de dados aceito      */
static HANDLE g_job_event;       /* auto-reset : main -> dados "tem trabalho"*/
static HANDLE g_transfer_done;   /* auto-reset : dados -> main "terminei"    */

/* --- Usados SÓ pela thread principal (ou escritos antes da outra nascer) - */
static SOCKET   g_ctrl = INVALID_SOCKET;
static struct sockaddr_in g_server_addr;
static uint32_t g_seq = 1;           /* 0 é o seq da mensagem de boas-vindas */
static int      g_binary = 1;        /* modo atual (o servidor começa BINARY) */
static char     g_hostname[256] = "?";
static char     g_dir[MAX_PATH]  = "/";

/*  Funções auxiliares */

/* Fecha o socket de escuta uma única vez, mesmo se as duas threads tentarem. */
static void close_listen_socket(void)
{
    EnterCriticalSection(&g_lock);
    if (g_listen != INVALID_SOCKET) {
#ifndef _Win32                                                                                              
        /* Linux/macOS: close() NÃO acorda uma thread presa em accept(); o
         * shutdown() antes dele acorda (accept falha e a thread sai). */
        shutdown(g_listen, SD_BOTH);
#endif
        closesocket(g_listen);
        g_listen = INVALID_SOCKET;   /* evita fechar duas vezes */
    }
    LeaveCriticalSection(&g_lock);
}

/* Guarda o resultado de um trabalho (chamado pela thread de dados). */
static void set_result(int ok, const char *fmt, ...)
{
    va_list args;
    EnterCriticalSection(&g_lock);
    g_result_ok = ok;
    va_start(args, fmt);
    vsnprintf(g_result_msg, sizeof(g_result_msg), fmt, args);
    va_end(args);
    LeaveCriticalSection(&g_lock);
}

static unsigned short create_data_listener(void)
{
    struct sockaddr_in addr;
    plat_socklen_t addr_len = sizeof(addr);
    SOCKET ls;

    ls = socket(AF_INET, SOCK_STREAM, IPPROTO_TCP);
    if (ls == INVALID_SOCKET) {
        print_wsa_error("socket (escuta de dados)");
        return 0;
    }

    memset(&addr, 0, sizeof(addr));
    addr.sin_family      = AF_INET;
    addr.sin_addr.s_addr = htonl(INADDR_ANY);
    addr.sin_port        = htons(0);          /* 0 = SO escolhe a porta */

    if (bind(ls, (struct sockaddr *)&addr, sizeof(addr)) == SOCKET_ERROR) {
        print_wsa_error("bind (escuta de dados)");
        closesocket(ls);
        return 0;
    }
    if (listen(ls, 1) == SOCKET_ERROR) {      /* só esperamos o servidor */
        print_wsa_error("listen (escuta de dados)");
        closesocket(ls);
        return 0;
    }
    /* getsockname: "qual porta o SO deu para este socket?" */
    if (getsockname(ls, (struct sockaddr *)&addr, &addr_len) == SOCKET_ERROR) {
        print_wsa_error("getsockname");
        closesocket(ls);
        return 0;
    }

    g_listen = ls;   /* a thread de dados ainda não existe: sem lock */
    return ntohs(addr.sin_port);
}

/* Conecta no canal de controle. Aceita IP ("192.168.0.10") ou nome ("maquina01"). */
static SOCKET connect_to_server(const char *host)
{
    struct addrinfo hints, *res = NULL, *p;
    char port_str[8];
    SOCKET s = INVALID_SOCKET;
    int r;

    memset(&hints, 0, sizeof(hints));
    hints.ai_family   = AF_INET;
    hints.ai_socktype = SOCK_STREAM;
    hints.ai_protocol = IPPROTO_TCP;

    snprintf(port_str, sizeof(port_str), "%d", CONTROL_PORT);
    r = getaddrinfo(host, port_str, &hints, &res);
    if (r != 0) {
        safe_printf("[ERRO] Não foi possível resolver '%s' (código %d: %s)\n",
                    host, r, wsa_error_text(r));
        return INVALID_SOCKET;
    }

    for (p = res; p != NULL; p = p->ai_next) {
        s = socket(p->ai_family, p->ai_socktype, p->ai_protocol);
        if (s == INVALID_SOCKET) continue;
        if (connect(s, p->ai_addr, (int)p->ai_addrlen) == 0) {
            memcpy(&g_server_addr, p->ai_addr, sizeof(g_server_addr));
            break;
        }
        print_wsa_error("connect (canal de controle)");
        closesocket(s);
        s = INVALID_SOCKET;
    }
    freeaddrinfo(res);
    return s;
}

/* Envia um pedido pelo canal de controle e espera a resposta.
 * Retorna 1 = recebeu resposta, 0/-1 = conexão perdida. */
static int send_command(uint8_t cmd, const char *arg, Packet *resp)
{
    uint32_t my_seq = g_seq++;
    int r;

    if (send_text(g_ctrl, my_seq, cmd, arg) != 0) {
        print_wsa_error("envio pelo canal de controle");
        return -1;
    }
    r = recv_packet(g_ctrl, resp);
    if (r <= 0) return r;

    if (resp->seq != my_seq) {
        safe_printf("[aviso] Resposta com seq=%u, mas o pedido era seq=%u\n",
                    (unsigned)resp->seq, (unsigned)my_seq);
    }
    return 1;
}

/*  THREAD DE DADOS: as transferências                                      */
/*  Cada do_xxx devolve 0 se o canal continua OK, -1 se o canal quebrou.    */

/* LS: imprime cada pedaço da listagem que chega, até o EOF. */
static int do_ls(SOCKET ds)
{
    Packet pkt;
    uint32_t expected = 0;

    for (;;) {
        int r = recv_packet(ds, &pkt);
        if (r <= 0) {
            set_result(0, "Canal de dados perdido durante o LS.");
            return -1;
        }
        if (pkt.seq != expected) {
            safe_printf("[dados] Aviso: esperava seq=%u, chegou seq=%u\n",
                        (unsigned)expected, (unsigned)pkt.seq);
        }
        expected = pkt.seq + 1;

        if (pkt.cmd == CMD_FILE_DATA) {
            safe_printf("%s", pkt.payload);
        } else if (pkt.cmd == CMD_EOF_DATA) {
            int ok = strncmp(pkt.payload, STATUS_OK, strlen(STATUS_OK)) == 0;
            if (ok) set_result(1, "%s", "");             /* listagem já impressa */
            else    set_result(0, "%s", pkt.payload);
            return 0;
        } else {
            set_result(0, "Pacote inesperado no LS: %s", cmd_name(pkt.cmd));
            return -1;
        }
    }
}

/* GET: recebe os pacotes e grava no arquivo local.
 * O arquivo local só é criado AGORA (depois que o servidor disse OK). Se
 * fosse criado antes, um "Arquivo não encontrado" no servidor deixaria um
 * arquivo vazio aqui — e pior, apagaria um arquivo local de mesmo nome. */

static int do_get(SOCKET ds, const ClientJob *job)
{
    Packet pkt;
    uint32_t expected = 0;
    uint64_t total = 0;
    int erro_gravacao = 0;
    char tamanho[40];
    DWORD t0 = GetTickCount();
    FILE *fp = fopen(job->filename, job->binary ? "wb" : "w");
    int erro_abertura = (fp == NULL);

    for (;;) {
        int r = recv_packet(ds, &pkt);
        if (r <= 0) {
            if (fp) { fclose(fp); remove(job->filename); }
            set_result(0, "Canal de dados perdido no meio do GET (arquivo descartado).");
            return -1;
        }
        if (pkt.seq != expected) {
            safe_printf("[dados] Aviso: esperava seq=%u, chegou seq=%u\n",
                        (unsigned)expected, (unsigned)pkt.seq);
        }
        expected = pkt.seq + 1;

        if (pkt.cmd == CMD_FILE_DATA) {
            /* Mesmo com erro local, continuamos LENDO até o EOF para não
             * dessincronizar o protocolo (ver comentário no servidor). */
            if (fp && !erro_gravacao && fwrite(pkt.payload, 1, pkt.len, fp) != pkt.len) {
                erro_gravacao = 1;
            }
            total += pkt.len;
        } else if (pkt.cmd == CMD_EOF_DATA) {
            break;
        } else {
            if (fp) { fclose(fp); remove(job->filename); }
            set_result(0, "Pacote inesperado no GET: %s", cmd_name(pkt.cmd));
            return -1;
        }
    }

    if (fp && fclose(fp) != 0) erro_gravacao = 1;
    format_bytes(total, tamanho, sizeof(tamanho));

    if (strncmp(pkt.payload, STATUS_OK, strlen(STATUS_OK)) != 0) {
        if (!erro_abertura) remove(job->filename);
        set_result(0, "Servidor: %s", pkt.payload);
    } else if (erro_abertura) {
        set_result(0, "Não foi possível criar '%s' aqui (permissão?).", job->filename);
    } else if (erro_gravacao) {
        remove(job->filename);
        set_result(0, "Erro ao gravar '%s' localmente (disco cheio?).", job->filename);
    } else {
        set_result(1, "'%s' recebido: %s em %u pacote(s), %.2f s.",
                   job->filename, tamanho, (unsigned)expected - 1,
                   (GetTickCount() - t0) / 1000.0);
    }
    return 0;
}

/* PUT: lê o arquivo local em blocos e envia; depois espera a confirmação. */
static int do_put(SOCKET ds, const ClientJob *job)
{
    char buf[MAX_PAYLOAD];
    Packet pkt;
    uint32_t seq = 0;
    uint64_t total = 0;
    size_t n;
    int erro_leitura, r;
    DWORD t0 = GetTickCount();

    while ((n = fread(buf, 1, sizeof(buf), job->fp)) > 0) {
        if (send_packet(ds, seq++, CMD_FILE_DATA, buf, (uint32_t)n) != 0) {
            fclose(job->fp);
            set_result(0, "Canal de dados perdido no meio do PUT.");
            return -1;
        }
        total += n;
    }
    erro_leitura = ferror(job->fp);
    fclose(job->fp);

    /* EOF com o nosso status: se a leitura falhou, o servidor descarta. */
    if (send_text(ds, seq, CMD_EOF_DATA,
                  erro_leitura ? "ERRO: falha ao ler o arquivo no cliente" : STATUS_OK) != 0) {
        set_result(0, "Canal de dados perdido ao finalizar o PUT.");
        return -1;
    }

    /* Espera a confirmação do servidor (também um EOF_DATA). */
    r = recv_packet(ds, &pkt);
    if (r <= 0 || pkt.cmd != CMD_EOF_DATA) {
        set_result(0, "Sem confirmação do servidor para o PUT.");
        return -1;
    }
    {
        int ok = strncmp(pkt.payload, STATUS_OK, strlen(STATUS_OK)) == 0;
        char tamanho[40];
        format_bytes(total, tamanho, sizeof(tamanho));
        if (ok) {
            set_result(1, "%s Enviados %s em %u pacote(s), %.2f s.", pkt.payload,
                       tamanho, (unsigned)seq, (GetTickCount() - t0) / 1000.0);
        } else {
            set_result(0, "%s", pkt.payload);
        }
    }
    return 0;
}

static unsigned __stdcall data_thread_func(void *arg)
{
    SOCKET ls, ds;
    struct sockaddr_in from;
    plat_socklen_t from_len;
    char from_str[32];
    ClientJob job;
    int r;
    (void)arg;

    EnterCriticalSection(&g_lock);
    ls = g_listen;
    LeaveCriticalSection(&g_lock);

    /* 1) Espera o servidor conectar (MODO ATIVO) */
    for (;;) {
        from_len = sizeof(from);
        ds = accept(ls, (struct sockaddr *)&from, &from_len);
        if (ds == INVALID_SOCKET) {
            /* A thread principal fechou a escuta: o servidor não conectou. */
            return 0;
        }
        /* Segurança: só aceita a conexão vinda do IP do servidor. */
        if (from.sin_addr.s_addr != g_server_addr.sin_addr.s_addr) {
            addr_to_string(&from, from_str, sizeof(from_str));
            safe_printf("[dados] Conexão recusada de %s (não é o servidor).\n", from_str);
            closesocket(ds);
            continue;
        }
        break;
    }

    addr_to_string(&from, from_str, sizeof(from_str));
    safe_printf("[dados] Canal de dados aceito: servidor conectou a partir de %s\n", from_str);
    set_recv_timeout(ds, DATA_TIMEOUT_MS);

    EnterCriticalSection(&g_lock);
    g_data = ds;
    g_data_alive = 1;
    LeaveCriticalSection(&g_lock);

    close_listen_socket();
    SetEvent(g_data_ready);

    /*2) Executa os trabalhos que a thread principal mandar */
    for (;;) {
        WaitForSingleObject(g_job_event, INFINITE);

        EnterCriticalSection(&g_lock);
        if (!g_running) {
            LeaveCriticalSection(&g_lock);
            break;
        }
        if (!g_has_job) {
            LeaveCriticalSection(&g_lock);
            continue;
        }
        job = g_job;                 /* copia e solta o lock logo */
        LeaveCriticalSection(&g_lock);

        switch (job.type) {
        case CMD_LS:  r = do_ls(ds);        break;
        case CMD_GET: r = do_get(ds, &job); break;
        case CMD_PUT: r = do_put(ds, &job); break;
        default:      r = 0; set_result(0, "Trabalho desconhecido."); break;
        }

        EnterCriticalSection(&g_lock);
        g_has_job = 0;
        if (r != 0) g_data_alive = 0;
        LeaveCriticalSection(&g_lock);

        SetEvent(g_transfer_done);   /* acorda a thread principal */
        if (r != 0) break;           /* canal quebrado: thread termina */
    }

    /* Esta thread é a "dona" do socket de dados: ela fecha. */
    EnterCriticalSection(&g_lock);
    closesocket(g_data);
    g_data = INVALID_SOCKET;
    g_data_alive = 0;
    LeaveCriticalSection(&g_lock);
    return 0;
}

/*Entrega um trabalho à thread de dados e ESPERA ela terminar.
 *
 * Esperar com INFINITE é seguro aqui porque a thread de dados SEMPRE chama
 * SetEvent(g_transfer_done) ao final (com sucesso ou erro), e os recv() do
 * canal de dados têm timeout (DATA_TIMEOUT_MS), então ela nunca trava para
 * sempre. */
static void run_transfer(const ClientJob *job)
{
    int ok;
    char msg[sizeof(g_result_msg)];

    EnterCriticalSection(&g_lock);
    if (!g_data_alive) {
        LeaveCriticalSection(&g_lock);
        if (job->fp) fclose(job->fp);
        safe_printf("[ERRO] Canal de dados indisponível. Reconecte o cliente.\n");
        return;
    }
    g_job = *job;
    g_has_job = 1;
    LeaveCriticalSection(&g_lock);

    SetEvent(g_job_event);
    WaitForSingleObject(g_transfer_done, INFINITE);

    EnterCriticalSection(&g_lock);
    ok = g_result_ok;
    snprintf(msg, sizeof(msg), "%s", g_result_msg);
    LeaveCriticalSection(&g_lock);

    if (msg[0] != '\0') {
        safe_printf(ok ? "[dados] %s\n" : "[dados] ERRO: %s\n", msg);
    }
}

/*  Comandos (thread principal)                                             */

static void print_help(void)
{
    safe_printf("Comandos disponíveis:\n"
                "  LS                 lista os arquivos do servidor\n"
                "  GET <arquivo>      baixa um arquivo do servidor\n"
                "  PUT <arquivo>      envia um arquivo desta pasta para o servidor\n"
                "  DELETE <arquivo>   apaga um arquivo do servidor\n"
                "  BIN                modo binário  (imagens, .exe, .zip, .pdf...)\n"
                "  ASCII              modo texto    (.txt, .c, .csv...)\n"
                "  QUIT               encerra a sessão\n"
                "  HELP               mostra esta ajuda\n"
                "Modo atual: %s\n", g_binary ? "BINARY" : "ASCII");
}

/*
 * Resultado de um comando no canal de controle. Retorna 1 se o servidor
 * respondeu OK, 0 se respondeu ERROR, -1 se a conexão caiu.
 */
static int simple_command(uint8_t cmd, const char *arg, int print_ok)
{
    Packet resp;
    int r = send_command(cmd, arg, &resp);
    if (r <= 0) return -1;
    if (resp.cmd == CMD_OK) {
        if (print_ok) safe_printf("[controle] %s\n", resp.payload);
        return 1;
    }
    safe_printf("[controle] ERRO: %s\n", resp.payload);
    return 0;
}

static void command_loop(void)
{
    char line[1024];
    ClientJob job;

    safe_printf("\nDigite HELP para ver os comandos.\n");

    for (;;) {
        char *cmd, *arg;
        int r = 1;

        /* Prompt exigido pelo enunciado: maquina:/diretorio/> */
        safe_printf("%s:%s> ", g_hostname, g_dir);
        if (fgets(line, sizeof(line), stdin) == NULL) {
            /* Fim da entrada (Ctrl+Z): sai como se fosse QUIT */
            simple_command(CMD_QUIT, NULL, 1);
            break;
        }
        line[strcspn(line, "\r\n")] = '\0';

        /* Separa "COMANDO argumento" (o argumento pode ter espaços). */
        cmd = line;
        while (*cmd == ' ' || *cmd == '\t') cmd++;
        if (*cmd == '\0') continue;
        arg = cmd;
        while (*arg != '\0' && *arg != ' ' && *arg != '\t') arg++;
        if (*arg != '\0') {
            *arg++ = '\0';
            while (*arg == ' ' || *arg == '\t') arg++;
        }
        {   /* tira espaços do fim do argumento */
            size_t n = strlen(arg);
            while (n > 0 && (arg[n - 1] == ' ' || arg[n - 1] == '\t')) arg[--n] = '\0';
        }

        memset(&job, 0, sizeof(job));

        if (_stricmp(cmd, "HELP") == 0 || strcmp(cmd, "?") == 0) {
            print_help();

        } else if (_stricmp(cmd, "LS") == 0) {
            r = simple_command(CMD_LS, NULL, 0);
            if (r == 1) {
                job.type = CMD_LS;
                run_transfer(&job);
            }

        } else if (_stricmp(cmd, "GET") == 0) {
            if (!is_valid_filename(arg)) {
                safe_printf("Uso: GET <arquivo>   (só o nome, sem caminho)\n");
                continue;
            }
            r = simple_command(CMD_GET, arg, 1);
            if (r == 1) {
                job.type = CMD_GET;
                job.binary = g_binary;
                snprintf(job.filename, sizeof(job.filename), "%s", arg);
                run_transfer(&job);
            }

        } else if (_stricmp(cmd, "PUT") == 0) {
            if (!is_valid_filename(arg)) {
                safe_printf("Uso: PUT <arquivo>   (arquivo da pasta atual, sem caminho)\n");
                continue;
            }
            /* Abre o arquivo local ANTES de pedir: se não existe, nem
             * incomodamos o servidor. */
            job.fp = fopen(arg, g_binary ? "rb" : "r");
            if (job.fp == NULL) {
                safe_printf("[ERRO] Arquivo local '%s' não encontrado.\n", arg);
                continue;
            }
            r = simple_command(CMD_PUT, arg, 1);
            if (r == 1) {
                job.type = CMD_PUT;
                job.binary = g_binary;
                snprintf(job.filename, sizeof(job.filename), "%s", arg);
                run_transfer(&job);     /* a thread de dados fecha o fp */
            } else {
                fclose(job.fp);
            }

        } else if (_stricmp(cmd, "DELETE") == 0) {
            if (!is_valid_filename(arg)) {
                safe_printf("Uso: DELETE <arquivo>\n");
                continue;
            }
            r = simple_command(CMD_DELETE, arg, 1);

        } else if (_stricmp(cmd, "BIN") == 0 || _stricmp(cmd, "BINARY") == 0) {
            r = simple_command(CMD_BIN, NULL, 1);
            if (r == 1) g_binary = 1;   /* só muda aqui se o servidor aceitou */

        } else if (_stricmp(cmd, "ASCII") == 0) {
            r = simple_command(CMD_ASCII, NULL, 1);
            if (r == 1) g_binary = 0;

        } else if (_stricmp(cmd, "QUIT") == 0) {
            simple_command(CMD_QUIT, NULL, 1);
            break;

        } else {
            safe_printf("Comando desconhecido: '%s'. Digite HELP.\n", cmd);
        }

        if (r < 0) {
            safe_printf("[ERRO] Conexão de controle com o servidor perdida.\n");
            break;
        }
    }
}

/*  main */
int main(int argc, char *argv[])
{
    const char *host = (argc > 1) ? argv[1] : "127.0.0.1";
    char username[MAX_USERNAME * 2];
    unsigned short data_port;
    char port_str[16];
    HANDLE data_thread = NULL;
    Packet resp;
    int r;

    console_init();
    if (net_init() != 0) {
        return 1;
    }

    InitializeCriticalSection(&g_lock);
    g_data_ready    = CreateEvent(NULL, TRUE,  FALSE, NULL);   /* manual-reset */
    g_job_event     = CreateEvent(NULL, FALSE, FALSE, NULL);   /* auto-reset   */
    g_transfer_done = CreateEvent(NULL, FALSE, FALSE, NULL);   /* auto-reset   */

    /* Nome de usuário */
    if (argc > 2) {
        snprintf(username, sizeof(username), "%s", argv[2]);
    } else {
        safe_printf("Nome de usuário: ");
        if (fgets(username, sizeof(username), stdin) == NULL) goto encerrar;
        username[strcspn(username, "\r\n")] = '\0';
    }
    if (!is_valid_username(username)) {
        safe_printf("[ERRO] Nome inválido (use 1 a 31 letras, números, '.', '-' ou '_').\n");
        goto encerrar;
    }

    /* 1) Socket de escuta para o canal de dados */
    data_port = create_data_listener();
    if (data_port == 0) goto encerrar;
    safe_printf("[cliente] Canal de dados vai esperar na porta local %u\n", (unsigned)data_port);

    /*2) Conexão de controle + boas-vindas */
    safe_printf("[cliente] Conectando em %s:%d ...\n", host, CONTROL_PORT);
    g_ctrl = connect_to_server(host);
    if (g_ctrl == INVALID_SOCKET) {
        safe_printf("[cliente] FALHA: não foi possível estabelecer a conexão de controle.\n");
        goto encerrar;
    }
    /* Timeout também no controle: se o servidor travar, não esperamos para sempre. */
    set_recv_timeout(g_ctrl, DATA_TIMEOUT_MS);
    safe_printf("[cliente] Conexão de controle estabelecida com sucesso.\n");

    r = recv_packet(g_ctrl, &resp);
    if (r <= 0) {
        safe_printf("[ERRO] O servidor fechou a conexão.\n");
        goto encerrar;
    }
    if (resp.cmd != CMD_OK) {
        /* Ex.: "Número de usuários excedido" */
        safe_printf("[servidor] %s\n", resp.payload);
        goto encerrar;
    }
    safe_printf("[servidor] %s\n", resp.payload);

    /* 3) Thread de dados  */
    data_thread = (HANDLE)_beginthreadex(NULL, 0, data_thread_func, NULL, 0, NULL);
    if (data_thread == NULL) {
        safe_printf("[ERRO] Não foi possível criar a thread de dados.\n");
        goto encerrar;
    }

    /* 4) LOGIN  */
    r = send_command(CMD_LOGIN, username, &resp);
    if (r <= 0) {
        safe_printf("[ERRO] Conexão perdida durante o login.\n");
        goto encerrar;
    }
    if (resp.cmd != CMD_OK) {
        safe_printf("[controle] Login recusado: %s\n", resp.payload);
        goto encerrar;
    }
    {
        /* Resposta: "maquina|diretorio|mensagem" */
        char *p1 = strchr(resp.payload, '|');
        char *p2 = (p1 != NULL) ? strchr(p1 + 1, '|') : NULL;
        if (p1 != NULL && p2 != NULL) {
            *p1 = '\0';
            *p2 = '\0';
            snprintf(g_hostname, sizeof(g_hostname), "%s", resp.payload);
            snprintf(g_dir, sizeof(g_dir), "%s", p1 + 1);
            safe_printf("[controle] %s\n", p2 + 1);
        } else {
            safe_printf("[controle] %s\n", resp.payload);
        }
    }

    /*  5) PORT: o servidor abre o canal de dados até nós */
    snprintf(port_str, sizeof(port_str), "%u", (unsigned)data_port);
    r = send_command(CMD_PORT, port_str, &resp);
    if (r <= 0) {
        safe_printf("[ERRO] Conexão perdida ao abrir o canal de dados.\n");
        goto encerrar;
    }
    if (resp.cmd != CMD_OK) {
        safe_printf("[controle] ERRO: %s\n", resp.payload);
        safe_printf("[dica] Verifique se o firewall do sistema está bloqueando o cliente (o servidor conecta de volta até ele).\n");
        goto encerrar;
    }
    safe_printf("[controle] %s\n", resp.payload);

    if (WaitForSingleObject(g_data_ready, 5000) == WAIT_TIMEOUT) {
        safe_printf("[ERRO] O canal de dados não foi aceito a tempo.\n");
        goto encerrar;
    }

    /*6) Laço de comandos */
    command_loop();

encerrar:
    /*
     * Encerramento em ordem:
     *  a) manda a thread de dados parar (g_running = 0) e a acorda;
     *  b) fecha a escuta (caso ela ainda esteja presa no accept);
     *  c) shutdown no socket de dados destrava qualquer recv/send dela;
     *  d) espera a thread terminar e só então libera o resto.
     */
    EnterCriticalSection(&g_lock);
    g_running = 0;
    if (g_data != INVALID_SOCKET) shutdown(g_data, SD_BOTH);
    LeaveCriticalSection(&g_lock);
    SetEvent(g_job_event);
    close_listen_socket();

    if (data_thread != NULL) {
        WaitForSingleObject(data_thread, INFINITE);
        CloseHandle(data_thread);
    }
    if (g_ctrl != INVALID_SOCKET) closesocket(g_ctrl);

    CloseHandle(g_data_ready);
    CloseHandle(g_job_event);
    CloseHandle(g_transfer_done);
    DeleteCriticalSection(&g_lock);
    net_cleanup();
    safe_printf("[cliente] Encerrado.\n");
    console_cleanup();
    return 0;
}
