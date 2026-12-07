Projeto de Redes de Computadores - Cliente-Servidor FTP em modo ativo (C)
Autores: Clewerton de Souza Santos e Luiz Davi Freitas Franco
Disciplina: Redes de Computadores (UEA/EST) - Prof. Ricardo Rios
Atividade: Implementation sources (codigo-fonte da implementacao)

Funciona em Windows, Linux e macOS (mesmo codigo-fonte nas tres plataformas).

Estrutura
  build.bat          compila no Windows (MinGW-w64 / gcc)
  Makefile           compila no Linux e no macOS (make)
  common/            protocol.h/.c (protocolo) e platform.h (camada de portabilidade)
  server/            server.c e data/ (pasta exposta pelo servidor)
  client/            client.c e teste_put.txt (arquivo de teste do PUT)
  tests/             run_tests.py: 16 testes automatizados (precisa de Python 3.8+)

Compilar
  Windows : build.bat
  Linux   : make          (precisa de gcc ou clang e make)
  macOS   : make          (precisa das Command Line Tools: xcode-select --install)

Executar (portas: controle 20001/TCP, dados 20000/TCP aberto pelo servidor)
  Windows : server\server.exe [max_clientes 2..10]
            cd client  e depois  client.exe [servidor] [usuario]
  Linux/macOS : ./server/server [max_clientes 2..10]
            cd client  e depois  ./client [servidor] [usuario]
  Exemplo: cliente em outra maquina -> client 192.168.0.10 ana
  Comandos: LS, GET <arq>, PUT <arq>, DELETE <arq>, BIN, ASCII, HELP, QUIT

Testes automatizados (depois de compilar, na pasta do projeto)
  Windows : python tests\run_tests.py
  Linux/macOS : python3 tests/run_tests.py
  Para rodar so alguns: python3 tests/run_tests.py t01 t09

Firewall: no modo ativo o servidor CONECTA no cliente; libere o programa cliente
(entrada) no firewall do sistema, alem da porta 20001/TCP no servidor.
