/*
 * ============================================================================
 *  common/protocol.c
 * ----------------------------------------------------------------------------
 *  Implementação das funções compartilhadas: inicialização do Winsock,
 *  impressão segura entre threads, tratamento de erros e, principalmente,
 *  o envio/recebimento de pacotes do nosso protocolo.
 * ============================================================================
 */
#include "protocol.h"   /* sempre primeiro: define _WIN32_WINNT e winsock2.h */

#include <stdio.h>
#include <stdarg.h>
#include <string.h>

/* ======================================================================== */
/*  Console seguro para várias threads                                      */
/* ======================================================================== */

/*
 * Tanto o cliente quanto o servidor têm várias threads imprimindo na tela ao
 * mesmo tempo. printf() sozinho não garante que a linha de uma thread não vai
 * sair "picotada" no meio da linha de outra. Por isso todas as impressões
 * passam por safe_printf(), que segura este CRITICAL_SECTION enquanto escreve.
 *
 * CRITICAL_SECTION é o "mutex leve" do Windows: só uma thread por vez
 * consegue entrar (EnterCriticalSection); as outras ficam esperando até a
 * primeira sair (LeaveCriticalSection).
 */
static CRITICAL_SECTION g_console_lock;
static int g_console_ready = 0;

void console_init(void)
{
    /*
     * Os arquivos-fonte estão salvos em UTF-8, então as strings com acento
     * ("conexão", "usuário") estão em UTF-8. O console do Windows, por padrão,
     * usa outra codificação (CP850/CP1252) e mostraria "conexÃ£o". Mudando o
     * console de SAÍDA para UTF-8, os acentos aparecem certos (Windows 10+).
     */
#ifdef _WIN32
    SetConsoleOutputCP(CP_UTF8);
#endif
    /* Linux/macOS: o terminal já usa UTF-8, nada a fazer. */

    InitializeCriticalSection(&g_console_lock);
    g_console_ready = 1;
}

void console_cleanup(void)
{
    if (g_console_ready) {
        g_console_ready = 0;
        DeleteCriticalSection(&g_console_lock);
    }
}

void safe_printf(const char *fmt, ...)
{
    va_list args;

    if (g_console_ready) EnterCriticalSection(&g_console_lock);

    va_start(args, fmt);
    vprintf(fmt, args);
    va_end(args);
    fflush(stdout);   /* garante que aparece JÁ, mesmo sem '\n' (prompt) */

    if (g_console_ready) LeaveCriticalSection(&g_console_lock);
}

/* ======================================================================== */
/*  Winsock                                                                 */
/* ======================================================================== */

int net_init(void)
{
#ifdef _WIN32
    WSADATA wsa;

    /*
     * No Windows, NENHUMA função de socket funciona antes de WSAStartup().
     * Ela carrega a DLL do Winsock e negocia a versão: pedimos a 2.2
     * (MAKEWORD(2,2)), que é a versão atual.
     */
    int r = WSAStartup(MAKEWORD(2, 2), &wsa);
    if (r != 0) {
        /* Aqui ainda não dá para usar WSAGetLastError: o erro vem no retorno */
        safe_printf("[ERRO] WSAStartup falhou: código %d\n", r);
        return -1;
    }
    if (LOBYTE(wsa.wVersion) != 2 || HIBYTE(wsa.wVersion) != 2) {
        safe_printf("[ERRO] Winsock 2.2 não está disponível.\n");
        WSACleanup();
        return -1;
    }
#else
    /*
     * Linux/macOS: não há WSAStartup. Só precisamos ignorar o SIGPIPE: sem
     * isso, um send() em uma conexão que o outro lado já fechou MATARIA o
     * programa inteiro; ignorando, send() apenas devolve erro (EPIPE).
     */
    signal(SIGPIPE, SIG_IGN);
#endif
    return 0;
}

void net_cleanup(void)
{
    /* Contraparte do WSAStartup: libera os recursos do Winsock. */
#ifdef _WIN32
    WSACleanup();
#endif
}

/* ======================================================================== */
/*  Erros                                                                   */
/* ======================================================================== */

/*
 * No Windows, funções de socket que falham retornam SOCKET_ERROR (ou
 * INVALID_SOCKET) e o MOTIVO fica guardado em WSAGetLastError() — não em
 * errno, como no Linux. Traduzimos os códigos mais comuns neste projeto.
 */
const char *wsa_error_text(int code)
{
    switch (code) {
    case WSAEADDRINUSE:    return "endereço/porta já em uso";
    case WSAECONNREFUSED:  return "conexão recusada (ninguém escutando nessa porta?)";
    case WSAETIMEDOUT:     return "tempo esgotado (firewall bloqueando? máquina inacessível?)";
    case WSAECONNRESET:    return "conexão encerrada à força pelo outro lado";
    case WSAECONNABORTED:  return "conexão abortada";
    case WSAEACCES:        return "permissão negada";
    case WSAENETUNREACH:   return "rede inacessível";
    case WSAEHOSTUNREACH:  return "host inacessível";
    case WSAENOTSOCK:      return "não é um socket (socket já fechado?)";
    case WSAEINTR:         return "operação interrompida (socket fechado por outra thread)";
    case WSAEADDRNOTAVAIL: return "endereço não disponível nesta máquina";
    case WSAHOST_NOT_FOUND:return "host não encontrado";
    case WSAESHUTDOWN:     return "socket já foi desligado (shutdown)";
    default:               return "erro de socket";
    }
}

void print_wsa_error(const char *contexto)
{
    int code = WSAGetLastError();
    safe_printf("[ERRO] %s: código %d (%s)\n", contexto, code, wsa_error_text(code));
}

const char *cmd_name(uint8_t cmd)
{
    switch (cmd) {
    case CMD_LOGIN:     return "LOGIN";
    case CMD_PORT:      return "PORT";
    case CMD_LS:        return "LS";
    case CMD_GET:       return "GET";
    case CMD_PUT:       return "PUT";
    case CMD_DELETE:    return "DELETE";
    case CMD_BIN:       return "BIN";
    case CMD_ASCII:     return "ASCII";
    case CMD_QUIT:      return "QUIT";
    case CMD_OK:        return "OK";
    case CMD_ERROR:     return "ERROR";
    case CMD_FILE_DATA: return "FILE_DATA";
    case CMD_EOF_DATA:  return "EOF_DATA";
    default:            return "DESCONHECIDO";
    }
}

void addr_to_string(const struct sockaddr_in *addr, char *out, size_t out_size)
{
    /*
     * inet_ntoa converte o IP (32 bits, ordem de rede) para "a.b.c.d".
     * ntohs converte a porta da ordem de rede para a ordem do PC.
     * (No Windows, inet_ntoa usa um buffer próprio de cada thread, então é
     * seguro chamá-la de threads diferentes; mesmo assim copiamos o resultado
     * na hora com snprintf.)
     */
    snprintf(out, out_size, "%s:%u",
             inet_ntoa(addr->sin_addr), (unsigned)ntohs(addr->sin_port));
}

void format_bytes(uint64_t n, char *out, size_t out_size)
{
    /*
     * Montamos os dígitos "na mão" (de trás para frente), colocando um ponto
     * a cada 3 dígitos. Fazemos assim porque o printf antigo do Windows
     * (msvcrt) não aceita "%llu" de forma confiável para inteiros de 64 bits
     * em todas as versões do MinGW, e arquivos podem passar de 4 GB.
     */
    char tmp[40];
    int i = 0, digitos = 0;

    do {
        if (digitos > 0 && digitos % 3 == 0) tmp[i++] = '.';
        tmp[i++] = (char)('0' + (n % 10));
        n /= 10;
        digitos++;
    } while (n > 0);

    /* inverte para a ordem normal de leitura */
    {
        size_t j = 0;
        while (i > 0 && j + 1 < out_size) out[j++] = tmp[--i];
        out[j] = '\0';
    }
    strncat(out, " bytes", out_size - strlen(out) - 1);
}

int is_valid_filename(const char *name)
{
    /* Nomes de dispositivo do Windows: abrir "CON" abre o CONSOLE, "NUL"
     * descarta tudo etc. Também valem com extensão ("con.txt"). */
    static const char *reservados[] = {
        "CON", "PRN", "AUX", "NUL",
        "COM1", "COM2", "COM3", "COM4", "COM5", "COM6", "COM7", "COM8", "COM9",
        "LPT1", "LPT2", "LPT3", "LPT4", "LPT5", "LPT6", "LPT7", "LPT8", "LPT9",
        NULL
    };
    size_t len, base_len, k;
    const char *p, *ponto;

    if (name == NULL) return 0;
    len = strlen(name);
    if (len == 0 || len >= MAX_FILENAME) return 0;

    /* "." e ".." são o diretório atual e o pai: nunca são arquivos válidos */
    if (strcmp(name, ".") == 0 || strcmp(name, "..") == 0) return 0;

    for (p = name; *p != '\0'; p++) {
        unsigned char c = (unsigned char)*p;
        /*
         * \ / e : separariam caminhos (ex.: "..\..\Windows\win.ini" ou "C:\segredo.txt").
         * Bloqueando-os, o cliente só enxerga arquivos DENTRO de data/.
         * Os outros são proibidos em nomes de arquivo no Windows.
         */
        if (c < 32 || strchr("\\/:*?\"<>|", c) != NULL) return 0;
    }

    /* Windows ignora espaço/ponto no fim do nome: "a.txt." vira "a.txt". */
    if (name[len - 1] == ' ' || name[len - 1] == '.') return 0;

    /* Compara a parte antes do primeiro ponto com os nomes reservados. */
    ponto = strchr(name, '.');
    base_len = (ponto != NULL) ? (size_t)(ponto - name) : len;
    for (k = 0; reservados[k] != NULL; k++) {
        if (strlen(reservados[k]) == base_len &&
            _strnicmp(name, reservados[k], base_len) == 0) {
            return 0;
        }
    }
    return 1;
}

int is_valid_username(const char *name)
{
    size_t len, i;
    if (name == NULL) return 0;
    len = strlen(name);
    if (len == 0 || len >= MAX_USERNAME) return 0;
    for (i = 0; i < len; i++) {
        unsigned char c = (unsigned char)name[i];
        int ok = (c >= 'a' && c <= 'z') || (c >= 'A' && c <= 'Z') ||
                 (c >= '0' && c <= '9') || c == '.' || c == '-' || c == '_';
        if (!ok) return 0;
    }
    return 1;
}

void set_recv_timeout(SOCKET s, DWORD ms)
{
#ifdef _WIN32
    /* No Windows, SO_RCVTIMEO recebe um DWORD em MILISSEGUNDOS. */
    if (setsockopt(s, SOL_SOCKET, SO_RCVTIMEO, (const char *)&ms, sizeof(ms)) == SOCKET_ERROR) {
        print_wsa_error("setsockopt(SO_RCVTIMEO)");
    }
#else
    /* No Linux/macOS, SO_RCVTIMEO recebe uma struct timeval. */
    struct timeval tv;
    tv.tv_sec  = (long)(ms / 1000);
    tv.tv_usec = (long)(ms % 1000) * 1000;
    if (setsockopt(s, SOL_SOCKET, SO_RCVTIMEO, &tv, sizeof(tv)) == SOCKET_ERROR) {
        print_wsa_error("setsockopt(SO_RCVTIMEO)");
    }
#endif
}

/* ======================================================================== */
/*  send_all / recv_all                                                     */
/* ======================================================================== */

int send_all(SOCKET s, const char *buf, int len)
{
    int total = 0;   /* quantos bytes já foram enviados */

    while (total < len) {
        /*
         * send() devolve quantos bytes conseguiu entregar ao sistema
         * operacional NESTA chamada — pode ser menos que (len - total).
         * Então avançamos o ponteiro e tentamos de novo com o resto.
         */
        int n = send(s, buf + total, len - total, 0);
        if (n == SOCKET_ERROR) {
            return -1;
        }
        total += n;
    }
    return 0;
}

int recv_all(SOCKET s, char *buf, int len)
{
    int total = 0;   /* quantos bytes já chegaram */

    while (total < len) {
        int n = recv(s, buf + total, len - total, 0);

        if (n == 0) {
            /*
             * recv() == 0 significa que o outro lado FECHOU a conexão.
             * Se isso acontece antes de chegar qualquer byte, é um
             * encerramento normal (ex.: o cliente saiu). Se acontece no meio
             * da mensagem, o pacote ficou truncado: isso é erro.
             */
            return (total == 0) ? 0 : -1;
        }
        if (n == SOCKET_ERROR) {
            return -1;
        }
        total += n;
    }
    return 1;
}

/* ======================================================================== */
/*  Pacotes                                                                 */
/* ======================================================================== */

int send_packet(SOCKET s, uint32_t seq, uint8_t cmd, const void *data, uint32_t len)
{
    /*
     * Montamos cabeçalho + payload em UM buffer só e fazemos UM send_all.
     * Por quê? Se fizéssemos dois envios pequenos seguidos (cabeçalho e
     * depois payload), o algoritmo de Nagle do TCP pode segurar o segundo
     * envio esperando a confirmação (ACK) do primeiro, o que às vezes causa
     * atrasos de ~200 ms por pacote. Um envio só evita esse problema.
     *
     * "static" NÃO pode ser usado aqui: várias threads chamam esta função ao
     * mesmo tempo, e cada uma precisa do seu próprio buffer (na pilha).
     */
    unsigned char buffer[HEADER_SIZE + MAX_PAYLOAD];
    uint32_t net_seq, net_len;

    if (len > MAX_PAYLOAD) {
        safe_printf("[ERRO] send_packet: payload de %u bytes excede o máximo (%d)\n",
                    (unsigned)len, MAX_PAYLOAD);
        return -1;
    }

    /* Converte para a ordem de bytes da rede (big-endian). */
    net_seq = htonl(seq);
    net_len = htonl(len);

    /*
     * memcpy em vez de "*(uint32_t*)buffer = net_seq": copiar byte a byte
     * evita problemas de alinhamento de memória e deixa explícito que o
     * cabeçalho é só uma sequência de bytes.
     */
    memcpy(buffer + 0, &net_seq, 4);   /* bytes 0..3: seq */
    buffer[4] = cmd;                   /* byte  4   : cmd (1 byte: sem ordem) */
    memcpy(buffer + 5, &net_len, 4);   /* bytes 5..8: len */

    if (len > 0) {
        memcpy(buffer + HEADER_SIZE, data, len);   /* bytes 9.. : payload */
    }

    return send_all(s, (const char *)buffer, (int)(HEADER_SIZE + len));
}

int send_text(SOCKET s, uint32_t seq, uint8_t cmd, const char *text)
{
    /* Mandamos só os caracteres, SEM o '\0' final: o "len" já diz o tamanho. */
    size_t n = (text != NULL) ? strlen(text) : 0;
    if (n > MAX_PAYLOAD) n = MAX_PAYLOAD;   /* trunca mensagens gigantes */
    return send_packet(s, seq, cmd, text, (uint32_t)n);
}

int recv_packet(SOCKET s, Packet *p)
{
    unsigned char header[HEADER_SIZE];
    uint32_t tmp;
    int r;

    /* 1) Lê exatamente os 9 bytes do cabeçalho. */
    r = recv_all(s, (char *)header, HEADER_SIZE);
    if (r <= 0) {
        return r;   /* 0 = conexão fechada; -1 = erro */
    }

    /* 2) Desmonta o cabeçalho, convertendo de volta para a ordem do PC. */
    memcpy(&tmp, header + 0, 4);
    p->seq = ntohl(tmp);
    p->cmd = header[4];
    memcpy(&tmp, header + 5, 4);
    p->len = ntohl(tmp);

    /*
     * 3) VALIDAÇÃO: nunca confie cegamente no que chega da rede. Se "len"
     *    viesse com, digamos, 1 milhão, leríamos além do fim de p->payload
     *    e corromperíamos a memória (buffer overflow).
     */
    if (p->len > MAX_PAYLOAD) {
        safe_printf("[ERRO] Pacote inválido: len=%u excede o máximo (%d)\n",
                    (unsigned)p->len, MAX_PAYLOAD);
        return -1;
    }

    /* 4) Lê exatamente "len" bytes de payload. */
    if (p->len > 0) {
        r = recv_all(s, p->payload, (int)p->len);
        if (r <= 0) {
            return -1;   /* fechou ou deu erro NO MEIO do pacote: truncado */
        }
    }

    /* 5) '\0' local: permite usar p->payload como string em printf, strcmp... */
    p->payload[p->len] = '\0';
    return 1;
}
