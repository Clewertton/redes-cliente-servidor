#!/usr/bin/env python3
"""
run_tests.py - testes automatizados do projeto FTP (Windows, Linux e macOS)

Uso (na pasta do projeto, depois de compilar):
    python tests/run_tests.py            # Linux/macOS: python3 tests/run_tests.py

Cada teste sobe um servidor e clientes REAIS (os executaveis compilados), usa
copias temporarias das pastas (nada do projeto e alterado) e confere o resultado
no terminal dos programas e nos arquivos gravados em disco.
Cobre o roteiro T01-T12 do relatorio e cenarios extras (concorrencia, protocolo).
"""
import hashlib, os, shutil, socket, struct, subprocess, sys, tempfile, threading, time

ROOT = os.path.abspath(os.path.join(os.path.dirname(__file__), ".."))
EXE = ".exe" if os.name == "nt" else ""
SERVER_EXE = os.path.join(ROOT, "server", "server" + EXE)
CLIENT_EXE = os.path.join(ROOT, "client", "client" + EXE)
EXEMPLO = os.path.join(ROOT, "server", "data", "exemplo.txt")

CMD = dict(LOGIN=1, PORT=2, LS=3, GET=4, PUT=5, DELETE=6, BIN=7, ASCII=8, QUIT=9,
           OK=100, ERROR=101, FILE_DATA=200, EOF_DATA=201)


class Proc:
    """Processo com a saida capturada por uma thread."""
    def __init__(self, args, cwd):
        self.p = subprocess.Popen(args, cwd=cwd, stdin=subprocess.PIPE,
                                  stdout=subprocess.PIPE, stderr=subprocess.STDOUT, bufsize=0)
        self.buf = b""
        self.lock = threading.Lock()
        threading.Thread(target=self._read, daemon=True).start()

    def _read(self):
        while True:
            chunk = self.p.stdout.read(1) if os.name == "nt" else os.read(self.p.stdout.fileno(), 65536)
            if not chunk:
                return
            with self.lock:
                self.buf += chunk

    @property
    def out(self):
        with self.lock:
            return self.buf.decode("utf-8", "replace")

    def mark(self):
        return len(self.out)

    def expect(self, text, timeout=15, since=0):
        end = time.time() + timeout
        while time.time() < end:
            if text in self.out[since:]:
                return True
            time.sleep(0.02)
        return False

    def send(self, line):
        self.p.stdin.write((line + "\n").encode())
        self.p.stdin.flush()

    def alive(self):
        return self.p.poll() is None

    def wait(self, timeout=15):
        try:
            return self.p.wait(timeout)
        except subprocess.TimeoutExpired:
            return None

    def kill(self):
        if self.alive():
            self.p.kill()
            self.p.wait()


class Env:
    """Servidor + clientes em pastas temporarias."""
    def __init__(self):
        self.tmp = tempfile.mkdtemp(prefix="ftptest_")
        self.sdir = os.path.join(self.tmp, "server")
        os.makedirs(os.path.join(self.sdir, "data"))
        shutil.copy(SERVER_EXE, self.sdir)
        shutil.copy(EXEMPLO, os.path.join(self.sdir, "data"))
        self.procs = []
        self.server = None
        self.n = 0

    @property
    def data(self):
        return os.path.join(self.sdir, "data")

    def start_server(self, max_clients=None):
        args = [os.path.join(self.sdir, "server" + EXE)] + ([str(max_clients)] if max_clients else [])
        self.server = Proc(args, self.sdir)
        self.procs.append(self.server)
        assert self.server.expect("Pressione Ctrl+C", 10), "servidor nao subiu:\n" + self.server.out
        return self.server

    def start_client(self, user, wait_prompt=True):
        self.n += 1
        cdir = os.path.join(self.tmp, "c%d" % self.n)
        os.makedirs(cdir)
        shutil.copy(CLIENT_EXE, cdir)
        c = Proc([os.path.join(cdir, "client" + EXE), "127.0.0.1", user], cdir)
        c.dir = cdir
        self.procs.append(c)
        if wait_prompt:
            assert c.expect("Digite HELP", 10), "cliente nao conectou:\n" + c.out
        return c

    def cmd(self, c, line, expect, timeout=15):
        m = c.mark()
        c.send(line)
        ok = c.expect(expect, timeout, m)
        return ok, c.out[m:]

    def close(self):
        for p in reversed(self.procs):
            p.kill()
        time.sleep(0.2)
        shutil.rmtree(self.tmp, ignore_errors=True)


def sha(path):
    h = hashlib.sha256()
    with open(path, "rb") as f:
        for b in iter(lambda: f.read(1 << 20), b""):
            h.update(b)
    return h.hexdigest()


def make_file(path, size, seed=1):
    import random
    r = random.Random(seed)
    with open(path, "wb") as f:
        left = size
        while left > 0:
            n = min(left, 1 << 20)
            f.write(r.randbytes(n))
            left -= n


def raw_connect():
    s = socket.create_connection(("127.0.0.1", 20001), 5)
    s.settimeout(5)
    return s


def raw_send(s, seq, cmd, payload=b""):
    s.sendall(struct.pack(">IBI", seq, cmd, len(payload)) + payload)


def raw_recv(s):
    def rd(n):
        b = b""
        while len(b) < n:
            c = s.recv(n - len(b))
            if not c:
                raise EOFError
            b += c
        return b
    seq, cmd, ln = struct.unpack(">IBI", rd(9))
    return seq, cmd, rd(ln).decode("utf-8", "replace")


# ------------------------------------------------------------------ testes
def t01_conexao_login(e):
    e.start_server()
    c = e.start_client("ana")
    assert c.expect(":/data/>", 5), c.out
    assert "Conexão de controle estabelecida" in c.out
    assert e.server.expect("| ana", 5) and e.server.expect("127.0.0.1:", 5), e.server.out
    assert "Conexão de dados estabelecida" in c.out


def t02_limite_sessoes(e):
    e.start_server(2)
    e.start_client("u1"); e.start_client("u2")
    c3 = e.start_client("u3", wait_prompt=False)
    assert c3.expect("Número de usuários excedido", 10), c3.out
    assert c3.wait(10) is not None, "cliente recusado deveria encerrar"
    assert e.server.expect("Número de usuários excedido", 5)


def t03_login_duplicado(e):
    e.start_server()
    e.start_client("ana")
    c2 = e.start_client("ANA", wait_prompt=False)
    assert c2.expect("Login recusado", 10), c2.out


def t04_ls(e):
    e.start_server()
    c = e.start_client("ana")
    ok, out = e.cmd(c, "LS", "arquivo(s)")
    assert ok and "exemplo.txt" in out and "1 arquivo(s), 0 pasta(s)" in out, out
    os.makedirs(os.path.join(e.data, "subpasta"))
    ok, out = e.cmd(c, "LS", "pasta(s)")
    assert "<DIR>" in out and "subpasta" in out and "1 arquivo(s), 1 pasta(s)" in out, out


def t05_get_ascii_bin(e):
    e.start_server()
    c = e.start_client("ana")
    for modo in ("ASCII", "BIN"):
        e.cmd(c, modo, "Modo")
        dest = os.path.join(c.dir, "exemplo.txt")
        if os.path.exists(dest): os.remove(dest)
        ok, out = e.cmd(c, "GET exemplo.txt", "recebido")
        assert ok, (modo, out)
        if modo == "BIN":
            assert sha(dest) == sha(EXEMPLO), (modo, out)
        else:
            # No modo ASCII o fim de linha pode mudar (LF <-> CRLF no Windows);
            # o conteudo deve ser igual ignorando essa diferenca.
            norm = lambda p: open(p, "rb").read().replace(b"\r\n", b"\n")
            assert norm(dest) == norm(EXEMPLO), (modo, out)
    ok, out = e.cmd(c, "GET naoexiste.txt", "não encontrado")
    assert ok and not os.path.exists(os.path.join(c.dir, "naoexiste.txt")), out


def t06_put_binario_integridade(e):
    e.start_server()
    c = e.start_client("ana")
    src = os.path.join(c.dir, "dados.bin")
    make_file(src, 5 * 1024 * 1024 + 123)
    ok, out = e.cmd(c, "PUT dados.bin", "gravado no servidor", 30)
    assert ok, out
    assert sha(os.path.join(e.data, "dados.bin")) == sha(src)
    os.rename(src, src + ".orig")
    ok, out = e.cmd(c, "GET dados.bin", "recebido", 30)
    assert ok and sha(src) == sha(src + ".orig"), out
    assert not os.path.exists(os.path.join(e.data, "dados.bin.part"))


def t07_delete(e):
    e.start_server()
    c = e.start_client("ana")
    ok, out = e.cmd(c, "DELETE exemplo.txt", "apagado")
    assert ok and not os.path.exists(os.path.join(e.data, "exemplo.txt")), out
    ok, out = e.cmd(c, "DELETE exemplo.txt", "não encontrado")
    assert ok, out
    os.makedirs(os.path.join(e.data, "pasta"))
    ok, out = e.cmd(c, "DELETE pasta", "ERRO")
    assert ok and os.path.isdir(os.path.join(e.data, "pasta")), out


def t08_nomes_invalidos(e):
    e.start_server()
    c = e.start_client("ana")
    open(os.path.join(c.dir, "ok.txt"), "w").write("x")
    for linha in ("GET ../x", "GET a/b", "GET CON", "GET NUL.txt", "PUT a:b", "DELETE ..", "GET a\\b"):
        m = c.mark()
        c.send(linha)
        time.sleep(0.4)
        out = c.out[m:]
        assert ("inválido" in out or "Uso:" in out), (linha, out)
    assert os.listdir(e.data) == ["exemplo.txt"], os.listdir(e.data)


def t09_acesso_concorrente(e):
    e.start_server()
    a = e.start_client("ana"); b = e.start_client("beto")
    big = os.path.join(a.dir, "grande.bin")
    make_file(big, 150 * 1024 * 1024)
    a.send("PUT grande.bin")
    assert e.server.expect("Recebido PUT grande.bin", 10)
    # durante o PUT o arquivo final ainda nao existe (so o .part): GET nao o encontra
    ok, out = e.cmd(b, "GET grande.bin", "não encontrado", 10)
    assert ok, out
    ok, out = e.cmd(b, "DELETE grande.bin", "em uso", 10)
    assert ok, out
    ok, out = e.cmd(b, "PUT exemplo2.txt", "Pronto", 10) if False else (True, "")
    open(os.path.join(b.dir, "grande.bin"), "wb").write(b"x")
    ok, out = e.cmd(b, "PUT grande.bin", "em uso", 10)
    assert ok, out
    assert a.expect("gravado no servidor", 120), a.out[-400:]
    assert sha(os.path.join(e.data, "grande.bin")) == sha(big)
    ok, out = e.cmd(b, "GET grande.bin", "recebido", 60)   # liberado depois
    assert ok, out


def t10_falha_no_meio_do_put(e):
    e.start_server()
    antigo = os.path.join(e.data, "doc.bin")
    # O cliente e morto assim que o .part aparece. Em maquinas muito rapidas o
    # envio pode terminar antes; nesse caso (PUT concluido) repete-se a tentativa.
    for tentativa in range(5):
        c = e.start_client("ana%d" % tentativa)
        make_file(antigo, 4096, seed=7)
        h_antigo = sha(antigo)
        big = os.path.join(c.dir, "doc.bin")
        if not os.path.exists(big):
            make_file(big, 400 * 1024 * 1024, seed=9)
        mark = len(e.server.out)
        c.send("PUT doc.bin")
        assert e.server.expect("Recebido PUT doc.bin", 10)
        t0 = time.time()
        while not os.path.exists(antigo + ".part") and time.time() - t0 < 5:
            time.sleep(0.001)
        existiu = os.path.exists(antigo + ".part")
        c.kill()
        assert e.server.expect("Sessão encerrada", 20), e.server.out[-500:]
        time.sleep(0.3)
        if "gravado no servidor" in e.server.out[mark:]:
            continue                       # terminou antes de matarmos: tenta de novo
        assert existiu, "o .part deveria existir durante o envio"
        assert not os.path.exists(antigo + ".part"), "o .part deveria ser removido"
        assert sha(antigo) == h_antigo, "arquivo anterior deveria estar intacto"
        return
    raise AssertionError("o envio sempre terminou antes de ser interrompido")


def t11_protocolo_bruto(e):
    e.start_server()
    s = raw_connect()
    assert raw_recv(s)[1] == CMD["OK"]                 # boas-vindas
    raw_send(s, 1, CMD["LS"])
    seq, cmd, msg = raw_recv(s)
    assert cmd == CMD["ERROR"] and "LOGIN" in msg.upper(), (cmd, msg)
    raw_send(s, 2, CMD["LOGIN"], b"bad name!")
    assert raw_recv(s)[1] == CMD["ERROR"]
    raw_send(s, 3, CMD["LOGIN"], b"raw")
    assert raw_recv(s)[1] == CMD["OK"]
    for porta in (b"0", b"abc", b"70000", b""):
        raw_send(s, 4, CMD["PORT"], porta)
        assert raw_recv(s)[1] == CMD["ERROR"], porta
    s.close()
    # len gigante no cabecalho: servidor deve derrubar so aquela sessao
    s2 = raw_connect(); raw_recv(s2)
    s2.sendall(struct.pack(">IBI", 1, CMD["LOGIN"], 0x7FFFFFFF))
    time.sleep(0.5)
    s2.close()
    c = e.start_client("depois")                       # servidor continua de pe
    assert c.expect(":/data/>", 5)
    assert e.server.alive()


def t12_quit(e):
    e.start_server()
    c = e.start_client("ana")
    ok, out = e.cmd(c, "QUIT", "Até logo")
    assert ok, out
    assert c.wait(10) == 0, "cliente deveria sair com codigo 0"
    assert e.server.expect("Sessões ativas: 0 de", 10), e.server.out[-400:]


def t13_clientes_simultaneos(e):
    e.start_server()
    src = os.path.join(e.data, "medio.bin")
    make_file(src, 20 * 1024 * 1024)
    cs = [e.start_client("u%d" % i) for i in range(10)]
    for c in cs:
        c.send("GET medio.bin")
    for c in cs:
        assert c.expect("recebido", 120), c.out[-300:]
        assert sha(os.path.join(c.dir, "medio.bin")) == sha(src)
    c11 = e.start_client("extra", wait_prompt=False)
    assert c11.expect("Número de usuários excedido", 10)


def t14_reinicio_do_servidor(e):
    e.start_server()
    c = e.start_client("ana")
    e.cmd(c, "GET exemplo.txt", "recebido")
    e.server.kill(); c.kill()
    time.sleep(0.2)
    e.start_server()                                    # mesma porta, na hora
    c2 = e.start_client("ana")
    assert c2.expect(":/data/>", 5)


def t16_segundo_servidor_recusado(e):
    e.start_server()
    s2 = Proc([os.path.join(e.sdir, "server" + EXE)], e.sdir)
    e.procs.append(s2)
    assert s2.expect("já existe um servidor", 10), s2.out
    assert s2.wait(10) not in (None, 0), "segundo servidor deveria sair com erro"
    c = e.start_client("ana")                 # o primeiro continua funcionando
    assert c.expect(":/data/>", 5)


def t15_servidor_cai_cliente_nao_trava(e):
    e.start_server()
    c = e.start_client("ana")
    e.server.kill()
    time.sleep(0.3)
    c.send("LS")
    assert c.wait(40) is not None, "cliente deveria encerrar quando o servidor some"


TESTS = [t01_conexao_login, t02_limite_sessoes, t03_login_duplicado, t04_ls, t05_get_ascii_bin,
         t06_put_binario_integridade, t07_delete, t08_nomes_invalidos, t09_acesso_concorrente,
         t10_falha_no_meio_do_put, t11_protocolo_bruto, t12_quit, t13_clientes_simultaneos,
         t14_reinicio_do_servidor, t15_servidor_cai_cliente_nao_trava, t16_segundo_servidor_recusado]


def main():
    for p in (SERVER_EXE, CLIENT_EXE):
        if not os.path.exists(p):
            print("Compile antes (make / build.bat): falta", p); return 2
    only = sys.argv[1:]
    falhas = 0
    for t in TESTS:
        if only and not any(o in t.__name__ for o in only):
            continue
        e = Env(); t0 = time.time()
        try:
            t(e)
            time.sleep(0.2)
            for pr in e.procs:   # sanitizadores / erros de execucao nos programas
                for marca in ("Sanitizer", "runtime error", "Segmentation", "WARNING: ThreadSanitizer"):
                    assert marca not in pr.out, "erro de execucao detectado: " + pr.out[-600:]
            print("PASSOU  %-38s %5.1fs" % (t.__name__, time.time() - t0))
        except Exception as ex:
            falhas += 1
            import traceback
            print("FALHOU  %-38s %5.1fs  %s" % (t.__name__, time.time() - t0, repr(ex)[:300]))
            traceback.print_exc(limit=2)
            if e.server: print("---- saida do servidor (final) ----\n" + e.server.out[-800:])
        finally:
            e.close()
    print("\n%d teste(s) com falha." % falhas if falhas else "\nTodos os testes passaram.")
    return 1 if falhas else 0


if __name__ == "__main__":
    sys.exit(main())
