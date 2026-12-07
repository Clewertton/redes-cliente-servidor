@echo off
REM  build.bat - compila o servidor e o cliente com MinGW (gcc)
REM
REM  Uso: abra o Prompt de Comando na pasta "projeto" e digite:  build
REM       (ou de dois cliques no arquivo)
REM
REM  -Wall -Wextra : liga quase todos os avisos do compilador (pegam bugs cedo)
REM  -Icommon      : diz ao gcc onde achar o "protocol.h"
REM  -lws2_32      : linka a biblioteca do Winsock 2. Precisa vir DEPOIS dos
REM                  arquivos .c, senao o linker nao encontra as funcoes.

REM Garante que estamos na pasta deste .bat (funciona com duplo clique)
cd /d "%~dp0"

set CFLAGS=-Wall -Wextra -O2 -Icommon

echo Compilando servidor...
gcc %CFLAGS% -o server\server.exe server\server.c common\protocol.c -lws2_32
if errorlevel 1 goto erro

echo Compilando cliente...
gcc %CFLAGS% -o client\client.exe client\client.c common\protocol.c -lws2_32
if errorlevel 1 goto erro

echo.
echo Build concluido com sucesso!
echo   Servidor: server\server.exe
echo   Cliente : client\client.exe
goto fim

:erro
echo.
echo *** ERRO na compilacao. Veja as mensagens acima. ***
pause
exit /b 1

:fim
