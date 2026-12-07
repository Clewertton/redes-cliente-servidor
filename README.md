# FTP cliente-servidor em modo ativo

Servidor e cliente FTP escritos em C, com protocolo próprio sobre TCP. Roda em Windows, Linux e macOS a partir do mesmo código-fonte.

Projeto da disciplina de Redes de Computadores (UEA/EST), prof. Ricardo Rios.
Autores: Clewerton de Souza Santos e Luiz Davi Freitas Franco.

## O que faz

- Servidor concorrente com 2 a 10 sessões simultâneas e tabela de controle (login e endereço de cada cliente).
- Canal de controle na porta 20001/TCP; canal de dados aberto pelo servidor, a partir da porta 20000/TCP, até o cliente (modo ativo).
- Comandos: `LS`, `GET`, `PUT`, `DELETE`, `BIN`, `ASCII`, `HELP`, `QUIT`.
- Pacotes com número de sequência, código do comando e payload (cabeçalho de 9 bytes).
- Cliente com duas threads: comandos e transferência de arquivos.
- PUT grava em `.part` e só substitui o arquivo ao final; nomes de arquivo são validados.

## Estrutura

```
common/    protocol.h, protocol.c (protocolo) e platform.h (portabilidade)
server/    server.c e data/ (pasta exposta pelo servidor)
client/    client.c e teste_put.txt
tests/     run_tests.py (16 testes automatizados)
build.bat  compila no Windows
Makefile   compila no Linux e no macOS
```

## Compilar

| Sistema | Comando | Requisitos |
|---|---|---|
| Windows | `.\build.bat` | MinGW-w64 (`gcc` no PATH) |
| Linux | `make` | `gcc` ou `clang`, `make` |
| macOS | `make` | `xcode-select --install` |

## Executar

Inicie o servidor primeiro, depois o cliente a partir da pasta `client`.

```
# Linux e macOS
./server/server [max_clientes]
cd client && ./client [servidor] [usuario]

# Windows
server\server.exe [max_clientes]
cd client && client.exe [servidor] [usuario]
```

`max_clientes` vai de 2 a 10 (padrão 10). `servidor` é um IP ou nome (padrão `127.0.0.1`). Exemplo em outra máquina: `./client 192.168.0.10 ana`.

No modo ativo o servidor conecta no cliente, então libere o cliente (conexões de entrada) no firewall, além da porta 20001/TCP no servidor.

## Testes

Precisa de Python 3.8+ e dos executáveis já compilados. Os testes usam o servidor e o cliente reais.

```
python3 tests/run_tests.py          # Linux e macOS
py tests\run_tests.py               # Windows
python3 tests/run_tests.py t01 t09  # só alguns
```

Cobrem login, limite de sessões, LS, GET/PUT/DELETE com comparação de hash, nomes inválidos, acesso concorrente, falha no meio de um PUT, protocolo malformado, 10 clientes simultâneos, reinício do servidor e segundo servidor na mesma porta.

## Estado da validação

- Linux: 16/16, também com ASan, UBSan e TSan; gcc e clang sem avisos.
- Windows (MinGW): 16/16.
- macOS: o código tem tratamento próprio, mas não foi testado em máquina real.
- Não foi testada a comunicação entre sistemas diferentes (por exemplo, cliente Windows com servidor Linux).

## Limitações

Sem senha nem criptografia, só modo ativo, só IPv4, sem subdiretórios, um canal de dados por sessão. Serve para estudo, não para redes não confiáveis.
