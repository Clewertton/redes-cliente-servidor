/* common/protocol.h
 * ----------------------------------------------------------------------------
 *  Definições do PROTOCOLO compartilhadas entre cliente e servidor.
 *
 *  Por que existe uma pasta "common"?
 *    Cliente e servidor precisam concordar EXATAMENTE sobre o formato das
 *    mensagens: quantos bytes cada campo tem, em que ordem eles vêm e o que
 *    cada código de comando significa. Se cada programa tivesse sua própria
 *    cópia dessas definições, bastaria alguém mudar uma delas para os dois
 *    pararem de se entender. Com um único arquivo incluído pelos dois, essa
 *    "língua comum" fica definida em um só lugar.
 *
 *  RESUMO DO PROTOCOLO (a "conversa" entre cliente e servidor)
 *  ------------------------------------------------------------------------
 *  Canal de CONTROLE (cliente conecta na porta 20001 do servidor):
 *
 *    servidor -> cliente : OK "boas-vindas"         (ou ERROR "Número de
 *                                                     usuários excedido")
 *    cliente  -> servidor: LOGIN "<usuario>"
 *    servidor -> cliente : OK "<maquina>|<diretorio>|<mensagem>"
 *    cliente  -> servidor: PORT "<porta de dados do cliente>"
 *         (o servidor CONECTA da porta 20000 até essa porta: modo ativo)
 *    servidor -> cliente : OK "Conexão de dados estabelecida..."
 *
 *    ... a partir daqui, comandos: LS, GET, PUT, DELETE, BIN, ASCII, QUIT
 *    Toda resposta do servidor usa o MESMO "seq" do pedido.
 *
 *  Canal de DADOS (aberto pelo servidor, da porta 20000 até o cliente):
 *
 *    LS / GET : servidor envia FILE_DATA, FILE_DATA, ..., EOF_DATA "OK"
 *    PUT      : cliente  envia FILE_DATA, FILE_DATA, ..., EOF_DATA "OK"
 *               servidor confirma com EOF_DATA "OK: N bytes gravados"
 *
 *    O "seq" no canal de dados recomeça em 0 a cada transferência e é
 *    incrementado a cada pacote, permitindo ao receptor conferir a ordem.
 */
#ifndef PROTOCOL_H
#define PROTOCOL_H

/*
 * _WIN32_WINNT diz aos headers do Windows qual a versão MÍNIMA do sistema que
 * vamos suportar (0x0601 = Windows 7). Algumas funções de rede, como
 * getaddrinfo(), só são declaradas pelos headers se essa macro tiver um valor
 * alto o bastante. Por isso ela precisa ser definida ANTES de qualquer include
 * do Windows — e é por isso que cliente e servidor incluem este arquivo
 * PRIMEIRO, antes de qualquer outro header.
 */
#ifdef _WIN32
#ifndef _WIN32_WINNT
#define _WIN32_WINNT 0x0601
#endif

/*
 * A ordem dos includes importa: winsock2.h tem que vir ANTES de windows.h.
 * O windows.h, sozinho, puxa o antigo winsock.h (versão 1), cujas definições
 * conflitam com as do winsock2.h e geram dezenas de erros de "redefinição".
 */
#include <winsock2.h>   /* sockets: socket, bind, listen, accept, send, recv  */
#include <ws2tcpip.h>   /* getaddrinfo e outras funções TCP/IP "modernas"     */
#include <windows.h>    /* CRITICAL_SECTION, eventos, FindFirstFile...        */
#else
/* Linux / macOS: headers POSIX equivalentes (ver platform.h) */
#include <sys/types.h>
#include <sys/time.h>
#include <sys/socket.h>
#include <netinet/in.h>
#include <arpa/inet.h>
#include <netdb.h>
#include <unistd.h>
#endif
#include <stdint.h>     /* uint8_t, uint32_t, uint64_t: tamanho EXATO         */
#include <stddef.h>     /* size_t                                             */
#include "platform.h"   /* camada de portabilidade Windows / Linux / macOS    */

/* ------------------------------------------------------------------------ */
/*  Portas definidas pelo enunciado                                          */
/* ------------------------------------------------------------------------ */
#define CONTROL_PORT 20001  /* servidor ESCUTA aqui: comandos e respostas     */
#define DATA_PORT    20000  /* porta de ORIGEM da conexão de dados, que é     */
                            /* aberta PELO SERVIDOR até o cliente (modo ativo)*/

/* ------------------------------------------------------------------------ */
/*  Limites                                                                  */
/* ------------------------------------------------------------------------ */
#define MAX_PAYLOAD  4096   /* máximo de bytes úteis em UM pacote. Arquivos   */
                            /* maiores são divididos em vários pacotes.       */
#define HEADER_SIZE  9      /* cabeçalho na rede: seq(4) + cmd(1) + len(4)    */
#define MAX_USERNAME 32     /* tamanho máximo do nome de usuário (com '\0')   */
#define MAX_FILENAME 256    /* tamanho máximo de nome de arquivo (com '\0')   */

/*
 * Tempo máximo (ms) que um recv() pode ficar esperando no canal de dados.
 * Sem isso, se o outro lado travar no meio de uma transferência, a thread
 * de dados ficaria esperando PARA SEMPRE.
 */
#define DATA_TIMEOUT_MS 30000

/*
 * ------------------------------------------------------------------------
 *  Códigos de comando (campo "cmd" do pacote)
 * ------------------------------------------------------------------------
 *  Separados em "faixas" para facilitar a leitura de logs:
 *     1..99    -> pedidos do cliente (canal de controle)
 *     100..199 -> respostas do servidor (canal de controle)
 *     200..255 -> mensagens do canal de dados
 */

/* --- Pedidos: cliente -> servidor, canal de CONTROLE (porta 20001) ------ */
#define CMD_LOGIN   1   /* comando interno; payload: nome do usuário          */
#define CMD_PORT    2   /* comando interno; payload: porta de dados (texto).  */
                        /* Mesmo papel do comando PORT do FTP real.           */
#define CMD_LS      3   /* listar o diretório do servidor (resposta: dados)   */
#define CMD_GET     4   /* payload: nome do arquivo a BAIXAR                  */
#define CMD_PUT     5   /* payload: nome do arquivo a ENVIAR                  */
#define CMD_DELETE  6   /* payload: nome do arquivo a apagar                  */
#define CMD_BIN     7   /* muda o modo de transferência para binário          */
#define CMD_ASCII   8   /* muda o modo de transferência para texto            */
#define CMD_QUIT    9   /* encerrar a sessão                                  */

/* --- Respostas: servidor -> cliente, canal de CONTROLE ------------------ */
#define CMD_OK      100 /* deu certo; payload: mensagem legível              */
#define CMD_ERROR   101 /* deu errado; payload: motivo do erro               */

/* --- Canal de DADOS (conexão aberta pelo servidor a partir da 20000) ---- */
#define CMD_FILE_DATA 200 /* um "pedaço" de arquivo (ou da listagem do LS)   */
#define CMD_EOF_DATA  201 /* FIM da transferência. payload: "OK..." se deu   */
                          /* certo, ou "ERRO: <motivo>" se deu errado        */

/* Prefixo que indica sucesso no payload de EOF_DATA. */
#define STATUS_OK "OK"

/*
 * ------------------------------------------------------------------------
 *  O pacote
 * ------------------------------------------------------------------------
 *  Esta struct é a representação do pacote NA MEMÓRIA do programa.
 *
 *  ATENÇÃO: nós NÃO enviamos a struct "crua" com send(&pacote, sizeof...).
 *  Dois motivos:
 *
 *   1) PADDING: o compilador insere bytes "vazios" entre os campos para
 *      alinhá-los na memória. Depois do "cmd" (1 byte) ele provavelmente
 *      coloca 3 bytes de enchimento para que "len" comece em um endereço
 *      múltiplo de 4. Ou seja, sizeof(Packet) NÃO é 4+1+4+4096, e outro
 *      compilador poderia montar a struct de outro jeito.
 *
 *   2) ORDEM DOS BYTES (endianness): o PC (x86) guarda inteiros com o byte
 *      menos significativo primeiro (little-endian), mas a convenção da rede
 *      é o byte MAIS significativo primeiro (big-endian, "network byte
 *      order"). Por isso convertemos com htonl() ao enviar e ntohl() ao
 *      receber.
 *
 *  Então "serializamos" campo a campo neste formato fixo de 9 bytes de
 *  cabeçalho, seguido do payload:
 *
 *     byte: 0        4    5        9                       9+len
 *           +--------+----+--------+------------------------+
 *           |  seq   |cmd |  len   |  payload (len bytes)   |
 *           +--------+----+--------+------------------------+
 *            4 bytes  1 b  4 bytes   0 a 4096 bytes
 *            (big-endian)  (big-endian)
 *
 *  Só os "len" bytes úteis do payload trafegam: se a mensagem tem 3 letras,
 *  mandamos 9 + 3 = 12 bytes, e não 4105.
 */
typedef struct {
    uint32_t seq;                     /* número de sequência do pacote       */
    uint8_t  cmd;                     /* código do comando (CMD_...)         */
    uint32_t len;                     /* quantos bytes do payload são úteis  */
    char     payload[MAX_PAYLOAD + 1];/* +1: espaço para um '\0' que nós     */
                                      /* adicionamos LOCALMENTE ao receber,  */
                                      /* para poder tratar o payload como    */
                                      /* string. Esse '\0' NÃO vai pela rede.*/
} Packet;

/* ------------------------------------------------------------------------ */
/*  Inicialização / finalização                                              */
/* ------------------------------------------------------------------------ */

/* Inicializa o Winsock (WSAStartup). Retorna 0 se deu certo, -1 se falhou.  */
int  net_init(void);

/* Libera o Winsock (WSACleanup). Chamar uma vez, no fim do programa.        */
void net_cleanup(void);

/* Prepara o console (UTF-8 para acentos + lock de impressão entre threads). */
void console_init(void);
void console_cleanup(void);

/* printf "seguro" para várias threads: nunca mistura linhas de threads      */
/* diferentes no meio do texto.                                              */
void safe_printf(const char *fmt, ...);

/* ------------------------------------------------------------------------ */
/*  Tratamento de erros e utilidades                                         */
/* ------------------------------------------------------------------------ */

/* Traduz alguns códigos de erro do Winsock para português.                  */
const char *wsa_error_text(int code);

/* Imprime "[ERRO] <contexto>: código N (descrição)" usando WSAGetLastError. */
void print_wsa_error(const char *contexto);

/* Nome legível de um código de comando (ex.: 4 -> "GET"). Útil nos logs.    */
const char *cmd_name(uint8_t cmd);

/* Converte um endereço IPv4 para o texto "IP:porta" (ex.: 127.0.0.1:50321). */
void addr_to_string(const struct sockaddr_in *addr, char *out, size_t out_size);

/* Escreve um tamanho em bytes de forma legível (ex.: "1.234.567 bytes").    */
void format_bytes(uint64_t n, char *out, size_t out_size);

/*
 * Valida um nome de arquivo recebido pela rede: só aceita nomes "simples",
 * sem caminho (sem \ / :), sem "..", sem caracteres proibidos no Windows e
 * sem nomes reservados (CON, NUL, COM1...). Retorna 1 = válido, 0 = inválido.
 * Isso impede que um cliente leia/apague arquivos FORA da pasta data/.
 */
int is_valid_filename(const char *name);

/* Valida um nome de usuário: 1 a 31 caracteres entre letras, números, '.',  */
/* '-' e '_'. Retorna 1 = válido, 0 = inválido.                              */
int is_valid_username(const char *name);

/* Liga um tempo máximo de espera para recv() neste socket (SO_RCVTIMEO).    */
void set_recv_timeout(SOCKET s, DWORD ms);

/* ------------------------------------------------------------------------ */
/*  Envio e recebimento                                                      */
/* ------------------------------------------------------------------------ */

/*
 * send_all / recv_all: o TCP é um FLUXO de bytes, não de mensagens.
 * Um único send() pode enviar só PARTE do que pedimos, e um único recv()
 * pode devolver só PARTE do que o outro lado mandou (ou pedaços de duas
 * mensagens juntas). Essas funções repetem send()/recv() até completar
 * exatamente "len" bytes.
 *
 * send_all: retorna 0 se enviou tudo, -1 em erro.
 * recv_all: retorna 1 se recebeu tudo,
 *           0 se a conexão foi fechada "limpa" antes de chegar qualquer byte,
 *          -1 em erro (incluindo conexão fechada NO MEIO da mensagem).
 */
int send_all(SOCKET s, const char *buf, int len);
int recv_all(SOCKET s, char *buf, int len);

/*
 * send_packet: monta cabeçalho + payload e envia tudo.
 *   Retorna 0 se deu certo, -1 em erro.
 * send_text: atalho para enviar uma string C como payload.
 * recv_packet: lê UM pacote completo para *p e coloca '\0' no fim do payload.
 *   Retorna 1 = ok, 0 = conexão fechada pelo outro lado, -1 = erro.
 */
int send_packet(SOCKET s, uint32_t seq, uint8_t cmd, const void *data, uint32_t len);
int send_text(SOCKET s, uint32_t seq, uint8_t cmd, const char *text);
int recv_packet(SOCKET s, Packet *p);

#endif /* PROTOCOL_H */
