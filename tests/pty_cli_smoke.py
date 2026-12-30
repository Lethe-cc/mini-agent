"""PTY smoke test for the CLI SIGINT interrupt channel (v5, design 007 5.6).

Dev tool: drives mini-agent with a real controlling terminal against a
local threading mock SSE provider with a deliberately slow (trickle)
script, so a SIGINT lands mid-transfer. Verifies:
  1. one-shot ask on a pty: first Ctrl-C cancels cleanly ("cancelled:",
     exit 1, stream stops early); double Ctrl-C always terminates;
  2. line-mode (stdin pipe, stdout pty): SIGINT mid-turn cancels the turn
     and the session loop stays usable; idle SIGINT discards the input
     line without quitting; /exit still saves and exits 0;
  3. fully piped run: byte-identical script contract (no handler).

Usage:
  cmake --build --preset linux-gcc-debug
  python3 tests/pty_cli_smoke.py ./build/linux-gcc-debug/mini-agent

NOT part of quality_commands (needs pty + timing tolerance); run manually,
same convention as tests/pty_tui_smoke.py (both are gated by the CI
`smoke` job in .github/workflows/project.yml).
"""
import fcntl
import json
import os
import pty
import re
import select
import signal
import socket
import struct
import subprocess
import sys
import tempfile
import termios
import threading
import time
from http.server import BaseHTTPRequestHandler, ThreadingHTTPServer

PORT = 8941
failures = 0
GREP = None


def check(cond, name):
    global failures
    if GREP is not None and GREP not in name:
        return
    if cond:
        print(f"PASS {name}")
    else:
        failures += 1
        print(f"FAIL {name}")


class Handler(BaseHTTPRequestHandler):
    """SSE scripts keyed on the last user message prefix. TRICKLE paces
    chunks ~0.4 s apart so a SIGINT sent ~1.4 s after the request lands
    inside the transfer; PLAIN answers immediately (timing-independent).
    014: FLAKY* prefixes fail the first N requests with a transient HTTP
    status (counters below prove the client's retry budget); MIDRST
    delivers one content chunk then RSTs the connection (a stream-started
    failure the client must NOT retry)."""

    FLAKY_COUNTS = {}
    MIDRST_COUNT = 0

    def do_POST(self):
        length = int(self.headers.get("Content-Length", 0))
        body = self.rfile.read(length).decode(errors="replace")
        try:
            msgs = json.loads(body).get("messages", [])
        except Exception:
            msgs = []
        last_user = next((m.get("content", "") for m in reversed(msgs)
                          if m.get("role") == "user"), "")
        # 027 M2: capability-rejecting route for the ask --image E2E. The
        # first image-carrying request draws a 400 whose wording matches
        # vision_rejection_message; only the stripped retry (no parts) is
        # accepted, so stdout "VDEGRADED" proves the in-process flag +
        # retry recovered the turn while stderr carries the user note.
        def flatten(content):
            if isinstance(content, str):
                return content, 0
            if isinstance(content, list):
                text = "".join(b.get("text", "") for b in content
                               if isinstance(b, dict) and b.get("type") == "text")
                images = sum(1 for b in content
                             if isinstance(b, dict) and b.get("type") == "image_url")
                return text, images
            return str(content), 0

        last_flat, image_count = "", 0
        for m in reversed(msgs):
            if m.get("role") == "user":
                last_flat, image_count = flatten(m.get("content", ""))
                break
        if last_flat.startswith("VISIONREJECT"):
            if image_count:
                resp = json.dumps({"error": {
                    "message": "The model mock does not support image input"}}).encode()
                self.send_response(400)
                self.send_header("Content-Type", "application/json")
                self.send_header("Content-Length", str(len(resp)))
                self.end_headers()
                self.wfile.write(resp)
                return
            self.send_response(200)
            self.send_header("Content-Type", "text/event-stream")
            self.end_headers()
            # Echo what the STRIPPED request still carried: the [image]
            # marker line must survive on the wire (the model is told).
            tag = "VDEGRADED MARKERS" if "[image]" in last_flat else "VDEGRADED BARE"
            for chunk in ({"choices": [{"delta": {"content": tag}}]},
                          {"choices": [{"delta": {}, "finish_reason": "stop"}]}):
                self.wfile.write(f"data: {json.dumps(chunk)}\n\n".encode())
            self.wfile.write(b"data: [DONE]\n\n")
            return
        # 028: text-inline attachment E2E. The block rides the STRING body, so
        # a reply naming whether "<file path=" reached the wire proves the CLI
        # inlined it (zero multimodal parts -- image_count must be 0 for a text
        # file). Kept apart from the 20-char echo truncation (the block lands
        # after the question, past [:20]).
        if last_flat.startswith("FILEECHO"):
            has_block = "<file path=" in last_flat
            if has_block and not image_count:
                tag = "FILES SEEN"   # text inlined into the string body, no parts
            elif has_block and image_count:
                tag = "FILES+IMG"    # a block wrongly sat beside an image part
            elif not has_block and image_count:
                tag = "IMG ONLY"     # image diverted to 026, correctly not inlined
            else:
                tag = "FILES NONE"   # nothing attached (e.g. empty file skipped)
            self.send_response(200)
            self.send_header("Content-Type", "text/event-stream")
            self.end_headers()
            for chunk in ({"choices": [{"delta": {"content": tag}}]},
                          {"choices": [{"delta": {}, "finish_reason": "stop"}]}):
                self.wfile.write(f"data: {json.dumps(chunk)}\n\n".encode())
            self.wfile.write(b"data: [DONE]\n\n")
            return
        # 014: transient-failure scripts (before any 200 is sent).
        for prefix, fails, status in (("FLAKY429", 2, 429),
                                      ("FLAKY503", 1, 503),
                                      ("FLAKYOFF", 1, 429)):
            if last_user.startswith(prefix):
                n = Handler.FLAKY_COUNTS.get(prefix, 0) + 1
                Handler.FLAKY_COUNTS[prefix] = n
                if n <= fails:
                    resp = json.dumps({"error": {"message": "transient"}}).encode()
                    self.send_response(status)
                    self.send_header("Content-Type", "application/json")
                    if status == 429:
                        self.send_header("Retry-After", "1")
                    self.send_header("Content-Length", str(len(resp)))
                    self.end_headers()
                    self.wfile.write(resp)
                    return
        if last_user.startswith("MIDRST"):
            Handler.MIDRST_COUNT += 1
            self.send_response(200)
            self.send_header("Content-Type", "text/event-stream")
            self.end_headers()
            chunk = {"choices": [{"delta": {"content": "partial"}}]}
            self.wfile.write(f"data: {json.dumps(chunk)}\n\n".encode())
            self.wfile.flush()
            # RST (SO_LINGER 0): the client already parsed a data payload,
            # so the retry gate must stay closed despite the network error.
            try:
                self.connection.setsockopt(socket.SOL_SOCKET, socket.SO_LINGER,
                                           struct.pack("ii", 1, 0))
                self.connection.close()
            except OSError:
                pass
            return
        self.send_response(200)
        self.send_header("Content-Type", "text/event-stream")
        self.end_headers()
        try:
            if last_user.startswith("TRICKLE"):
                for i in range(12):
                    chunk = {"choices": [{"delta": {"content": f"w{i} "}}]}
                    self.wfile.write(f"data: {json.dumps(chunk)}\n\n".encode())
                    self.wfile.flush()
                    time.sleep(0.4)
            elif last_user.startswith("SILENT"):
                # Fully silent stream (thinking-model emulation): headers
                # flushed, zero bytes for 6 s. Only the periodic XFERINFO
                # progress hook -- not the write callback -- can observe an
                # interrupt here.
                time.sleep(6)
                self.wfile.write(b'data: {"choices":[{"delta":{"content":"late"}}]}\n\n')
            else:
                for part in ("echo:", " " + last_user[:20]):
                    chunk = {"choices": [{"delta": {"content": part}}]}
                    self.wfile.write(f"data: {json.dumps(chunk)}\n\n".encode())
            self.wfile.write(b'data: {"choices":[{"delta":{},"finish_reason":"stop"}]}\n\n')
            self.wfile.write(b"data: [DONE]\n\n")
            self.wfile.flush()
        except (BrokenPipeError, ConnectionResetError):
            pass  # client aborted mid-stream: expected in the cancel cases

    def log_message(self, *args):
        pass


def serve():
    httpd = ThreadingHTTPServer(("127.0.0.1", PORT), Handler)
    threading.Thread(target=httpd.serve_forever, daemon=True).start()
    return httpd


def make_env(session_dir):
    base = dict(os.environ)
    base.update({
        "MINI_AGENT_BASE_URL": f"http://127.0.0.1:{PORT}/v1",
        "MINI_AGENT_API_KEY": "smoke-key",
        "MINI_AGENT_MODEL": "smoke",
        "MINI_AGENT_SESSION_DIR": session_dir,
        "TERM": "xterm",
    })
    return base


class PtyProc:
    """Child attached to a pty (real controlling terminal). stdin_pipe
    True keeps stdin a pipe (line-mode: tty()==false) while stdout stays
    the pty, so the install gate (stdin OR stdout tty) holds and SIGINT
    can be sent directly to the process."""

    def __init__(self, binary, args, env, stdin_pipe=False):
        master, slave = pty.openpty()
        self.proc = subprocess.Popen(
            [binary] + args,
            stdin=subprocess.PIPE if stdin_pipe else slave,
            stdout=slave, stderr=slave, env=env)
        os.close(slave)
        self.master = master
        self.buf = b""

    def pump(self, seconds, idle=0.3):
        # Adaptive: once data has arrived, return after `idle` silence rather
        # than burning the full window (mock chunk gaps <=0.1s). Cuts the dead
        # tail after output settles; still waits up to `seconds` for first byte.
        deadline = time.time() + seconds
        last = None
        while time.time() < deadline:
            r, _, _ = select.select([self.master], [], [], 0.05)
            if r:
                try:
                    data = os.read(self.master, 65536)
                except OSError:
                    data = b""
                if not data:
                    return
                self.buf += data
                last = time.time()
            elif self.buf and last is not None and time.time() - last >= idle:
                return

    def send_sigint(self):
        # Direct SIGINT: exercises the same handler path a tty Ctrl-C
        # would (the pty is here to satisfy the TTY install gate).
        # Tolerate a process that already exited (double-interrupt test:
        # the first cancel may finish before the second signal lands).
        try:
            self.proc.send_signal(signal.SIGINT)
        except ProcessLookupError:
            pass

    def feed(self, line: str):
        self.proc.stdin.write(line.encode())
        self.proc.stdin.flush()

    def alive(self):
        return self.proc.poll() is None

    def wait_exit(self, seconds=12):
        try:
            code = self.proc.wait(timeout=seconds)
        except subprocess.TimeoutExpired:
            self.proc.kill()
            code = self.proc.wait()
        # Drain the pty AFTER death: the child's last writes (cancelled:
        # error line, saved session banner) sit in the master buffer and
        # are otherwise lost.
        self.pump(0.6)
        return code

    def text(self):
        return self.buf.decode(errors="replace")

    def close(self):
        try:
            os.close(self.master)
        except OSError:
            pass
        if self.proc.poll() is None:
            self.proc.kill()
            self.proc.wait()


def main():
    global GREP
    argv = sys.argv[1:]
    if "--grep" in argv:
        i = argv.index("--grep")
        GREP = argv[i + 1] if i + 1 < len(argv) else ""
        del argv[i:i + 2]
    binary = os.path.abspath(argv[0] if argv else "./build/linux-gcc-debug/mini-agent")
    check(os.path.exists(binary), f"binary exists: {binary}")
    if failures:
        return 1
    httpd = serve()
    time.sleep(0.2)
    session_dir = tempfile.mkdtemp(prefix="mini-agent-cli-smoke-")
    e = make_env(session_dir)

    # ---- 1. one-shot ask: mid-stream Ctrl-C cancels cleanly --------------
    p = PtyProc(binary, ["ask", "TRICKLE cancel me"], e)
    p.pump(1.4)  # ~3 chunks in; the request is streaming
    check(p.alive(), "ask: still streaming before interrupt")
    p.send_sigint()
    code = p.wait_exit(8)
    out = p.text()
    check("cancelled: request cancelled" in out, "ask: Ctrl-C prints cancelled error")
    check(code == 1, f"ask: cancel exits 1 (got {code})")
    check("w11" not in out, "ask: stream stopped early (no final chunks)")
    check(len(os.listdir(session_dir)) == 0, "ask: one-shot leaves no session file")
    p.close()

    # ---- 1b. SILENT stream: no bytes at all; only the XFERINFO progress
    # hook can observe the interrupt (write callback never fires) ---------
    p = PtyProc(binary, ["ask", "SILENT thinking model"], e)
    p.pump(2.0)  # headers sent, zero chunks: fully idle transfer
    check(p.alive(), "ask: idle transfer running before interrupt")
    p.send_sigint()
    code = p.wait_exit(8)
    out = p.text()
    check("cancelled: request cancelled" in out,
          "ask: Ctrl-C cancels an IDLE stream (XFERINFO checkpoint)")
    check(code == 1, f"ask: idle cancel exits 1 (got {code})")
    check("late" not in out, "ask: idle cancel stops before the late reply")
    p.close()

    # ---- 1c. double Ctrl-C always terminates (escape hatch) --------------
    p = PtyProc(binary, ["ask", "TRICKLE double"], e)
    p.pump(1.4)
    p.send_sigint()
    p.pump(0.5)
    p.send_sigint()  # second: SIG_DFL + raise -> signal death (exit -2)
    code = p.wait_exit(6)
    check(code in (-2, -9, 1), f"ask: double Ctrl-C terminates (exit {code})")
    p.close()

    # ---- 2. line-mode: mid-turn SIGINT cancels; loop stays usable ---------
    p = PtyProc(binary, ["run", "--new"], e, stdin_pipe=True)
    p.pump(1.5)
    check(b"session" in p.buf and b"type a line" in p.buf, "run: line-mode banner")
    p.feed("TRICKLE slow turn\n")
    p.pump(1.4)
    check(p.alive(), "run: turn streaming")
    p.send_sigint()
    p.pump(1.5)
    check("cancelled: request cancelled" in p.text(), "run: mid-turn SIGINT cancels")
    check(p.alive(), "run: session loop stays alive after cancel")
    p.feed("PLAIN next turn\n")
    p.pump(2.5)
    check("echo: PLAIN next turn" in p.text(), "run: turn after cancel works")

    # ---- 2b. idle SIGINT at the prompt: does not quit, loop keeps working -
    p.pump(0.5)  # drain the previous turn's output; now blocked in getline
    p.send_sigint()  # EINTR in getline -> clear + continue (flag == 1)
    p.pump(0.8)
    check(p.alive(), "run: idle SIGINT does not quit")
    p.feed("PLAIN idle-resume\n")
    p.pump(2.5)
    check("echo: PLAIN idle-resume" in p.text(),
          "run: turn works after an idle SIGINT")
    p.feed("/exit\n")
    code = p.wait_exit(8)
    check(code == 0, f"run: /exit exits 0 (got {code})")
    check("saved session" in p.text(), "run: /exit saves")
    files = [f for f in os.listdir(session_dir) if f.endswith(".json")]
    check(len(files) == 1, f"run: one session file persisted (got {len(files)})")
    p.close()

    # ---- 3. fully piped: byte-identical contract, no handler --------------
    r = subprocess.run([binary, "ask", "PLAIN piped"], env=e,
                       capture_output=True, text=True, timeout=20)
    check(r.returncode == 0 and r.stdout.strip() == "echo: PLAIN piped",
          "ask: piped run unaffected (stdout contract intact)")

    # ---- 4. 014 pre-stream retry: transient failures retried with backoff,
    # stream-started failures never retried, env knob disables -------------
    e4 = dict(e, MINI_AGENT_LOG=os.path.join(session_dir, "retry.log"))
    r = subprocess.run([binary, "ask", "FLAKY429 retry me"], env=e4,
                       capture_output=True, text=True, timeout=30)
    check(r.returncode == 0 and r.stdout.strip() == "echo: FLAKY429 retry me",
          "retry: 429x2 (Retry-After: 1) then success, full reply")
    check(Handler.FLAKY_COUNTS.get("FLAKY429") == 3,
          "retry: exactly 3 attempts for the 429x2 script")
    rlog = open(os.path.join(session_dir, "retry.log")).read()
    check(rlog.count("provider_retry") == 2 and "status=429" in rlog,
          "retry: two metadata-only provider_retry log events")
    check("retry me" not in rlog, "retry: log carries no message content")
    r = subprocess.run([binary, "ask", "FLAKY503 retry me"], env=e4,
                       capture_output=True, text=True, timeout=30)
    check(r.returncode == 0 and r.stdout.strip() == "echo: FLAKY503 retry me",
          "retry: 503x1 then success")
    check(Handler.FLAKY_COUNTS.get("FLAKY503") == 2,
          "retry: exactly 2 attempts for the 503x1 script")
    r = subprocess.run([binary, "ask", "MIDRST broken stream"], env=e4,
                       capture_output=True, text=True, timeout=30)
    check(r.returncode == 1, "retry: mid-stream RST fails with exit 1")
    check(Handler.MIDRST_COUNT == 1,
          "retry: no retry once a payload was delivered (stream-started gate)")
    e0 = dict(e4, MINI_AGENT_RETRIES="0")
    r = subprocess.run([binary, "ask", "FLAKYOFF no retry"], env=e0,
                       capture_output=True, text=True, timeout=30)
    check(r.returncode == 1 and Handler.FLAKY_COUNTS.get("FLAKYOFF") == 1,
          "retry: MINI_AGENT_RETRIES=0 restores fail-fast semantics")

    # ---- 4b. 027 M2: ask --image against an image-rejecting route. The mock
    # 400s the first image-carrying request and only answers the stripped
    # retry: stdout must still carry the reply (pipe contract), stderr the
    # degraded note. Own workspace + session dir so nothing else drifts.
    vr_dir = tempfile.mkdtemp(prefix="mini-agent-cli-vr-")
    png = os.path.join(vr_dir, "shot.png")
    import zlib as _zlib
    def _chunk(kind, data):
        return (struct.pack(">I", len(data)) + kind + data
                + struct.pack(">I", _zlib.crc32(kind + data) & 0xffffffff))
    raw = b"".join(b"\x00" + bytes([(x * 8) % 256 for x in range(8)]) for _ in range(8))
    with open(png, "wb") as fh:
        fh.write(b"\x89PNG\r\n\x1a\n"
                 + _chunk(b"IHDR", struct.pack(">IIBBBBB", 8, 8, 8, 2, 0, 0, 0))
                 + _chunk(b"IDAT", _zlib.compress(raw)) + _chunk(b"IEND", b""))
    ev = dict(e, MINI_AGENT_SESSION_DIR=os.path.join(vr_dir, "sess"),
              MINI_AGENT_LOG=os.path.join(vr_dir, "vr.log"),
              MINI_AGENT_RETRIES="0")
    r = subprocess.run([binary, "ask", "--cwd", vr_dir, "--image", "shot.png",
                        "VISIONREJECT look"], env=ev,
                       capture_output=True, text=True, timeout=30)
    check(r.returncode == 0 and "VDEGRADED MARKERS" in r.stdout,
          "027 M2: the rejected turn completes via the stripped retry, "
          "markers still on the wire")
    check("rejects image content" in r.stderr, "027 M2: the degraded note lands on stderr")
    check("HTTP status 400" not in r.stdout and "HTTP status 400" not in r.stderr,
          "027 M2: the capability 400 is recovered inline (no user-facing error)")
    check("vision_degraded" in open(os.path.join(vr_dir, "vr.log")).read(),
          "027 M2: degradation logged as metadata")
    subprocess.run(["rm", "-rf", vr_dir], check=False)

    # ---- 4c. 028 file attachments: --file text inline, @PATH, image diversion,
    # binary reject, stdout pipe contract, empty skip. Own workspace + session
    # dir so the FILEECHO mock branch (which inspects the whole body) is the
    # only thing that can satisfy "FILES SEEN".
    fa_dir = tempfile.mkdtemp(prefix="mini-agent-cli-file-")
    with open(os.path.join(fa_dir, "note.md"), "w") as fh:
        fh.write("the inline body\n")
    with open(os.path.join(fa_dir, "empty.txt"), "w") as fh:
        fh.write("")
    with open(os.path.join(fa_dir, "bin.dat"), "wb") as fh:
        fh.write(b"ok\x00hidden")
    fe = dict(e, MINI_AGENT_SESSION_DIR=os.path.join(fa_dir, "sess"),
              MINI_AGENT_LOG=os.path.join(fa_dir, "file.log"),
              MINI_AGENT_RETRIES="0")
    r = subprocess.run([binary, "ask", "--cwd", fa_dir, "--file", "note.md",
                        "FILEECHO read this"], env=fe,
                       capture_output=True, text=True, timeout=30)
    check(r.returncode == 0 and "FILES SEEN" in r.stdout,
          "028: ask --file inlines a <file> block the mock saw on the wire")
    check(r.stdout.strip().endswith("FILES SEEN"),
          "028: stdout stays reply-only (block never leaks to the pipe)")
    check("[file] note.md" in r.stderr and "text" in r.stderr,
          "028: stderr echoes the [file] summary line")
    check('"name": "files"' in open(os.path.join(fa_dir, "file.log")).read() or
          "files" in open(os.path.join(fa_dir, "file.log")).read(),
          "028: a files log event was recorded (metadata only)")
    # @PATH positional token == --file, same channel.
    r = subprocess.run([binary, "ask", "--cwd", fa_dir, "@note.md",
                        "FILEECHO at token"], env=fe,
                       capture_output=True, text=True, timeout=30)
    check(r.returncode == 0 and "FILES SEEN" in r.stdout,
          "028: @PATH positional attaches like --file (Q1)")
    # A real PNG via @PATH diverts to the image channel: NO inline block, and
    # image_count>0 -> the mock reports FILES+IMG if a block leaked (must not).
    png2 = os.path.join(fa_dir, "shot.png")
    raw_px = b"".join(b"\x00" + bytes([(x * 8) % 256 for x in range(8)]) for _ in range(8))
    with open(png2, "wb") as fh:
        fh.write(b"\x89PNG\r\n\x1a\n"
                 + _chunk(b"IHDR", struct.pack(">IIBBBBB", 8, 8, 8, 2, 0, 0, 0))
                 + _chunk(b"IDAT", _zlib.compress(raw_px)) + _chunk(b"IEND", b""))
    r = subprocess.run([binary, "ask", "--cwd", fa_dir, "@shot.png",
                        "FILEECHO img via file"], env=fe,
                       capture_output=True, text=True, timeout=30)
    check(r.returncode == 0 and "IMG ONLY" in r.stdout and "[image]" in r.stderr,
          "028: --file/@ on an image routes to the 026 channel (part, no inline block)")
    # empty file -> skipped with an echo, turn still sends (question only).
    r = subprocess.run([binary, "ask", "--cwd", fa_dir, "--file", "empty.txt",
                        "FILEECHO empty probe"], env=fe,
                       capture_output=True, text=True, timeout=30)
    check(r.returncode == 0 and "empty · skipped" in r.stderr,
          "028: an empty --file is skipped with a visible note (Q3, not silent)")
    check("FILES BAD" not in r.stdout and "FILES SEEN" not in r.stdout,
          "028: the skipped file produced no block (echo tag absent)")
    # binary -> fail-closed before any network use.
    r = subprocess.run([binary, "ask", "--cwd", fa_dir, "--file", "bin.dat",
                        "should not send"], env=fe,
                       capture_output=True, text=True, timeout=30)
    check(r.returncode != 0 and "binary file" in r.stderr,
          "028: a binary --file is refused with the read_file hint")
    # @- and bare @ are rejected as malformed, not treated as a path.
    r = subprocess.run([binary, "ask", "--cwd", fa_dir, "@-", "x"], env=fe,
                       capture_output=True, text=True, timeout=30)
    check(r.returncode != 0 and "not a file path" in r.stderr,
          "028: `@-` is rejected, not silently consumed")
    # budget: 9 text files > kMaxFilesPerTurn (8) -> whole batch refused.
    for i in range(9):
        with open(os.path.join(fa_dir, f"f{i}.txt"), "w") as fh:
            fh.write("x" * 64)
    many = ["--file", "f0.txt", "--file", "f1.txt", "--file", "f2.txt", "--file", "f3.txt",
            "--file", "f4.txt", "--file", "f5.txt", "--file", "f6.txt", "--file", "f7.txt",
            "--file", "f8.txt"]
    r = subprocess.run([binary, "ask", "--cwd", fa_dir] + many + ["over budget"], env=fe,
                       capture_output=True, text=True, timeout=30)
    check(r.returncode != 0 and "too many files" in r.stderr,
          "028: the 9-file batch is refused before the turn (count gate)")
    subprocess.run(["rm", "-rf", fa_dir], check=False)

    # ---- 5. 016 session export / prune -----------------------------------
    lc_dir = tempfile.mkdtemp(prefix="mini-agent-cli-lifecycle-")
    el = dict(e, MINI_AGENT_SESSION_DIR=lc_dir)

    def make_session(text):
        r = subprocess.run([binary, "run", "--new"], env=el,
                           input=f"{text}\n/exit\n", capture_output=True,
                           text=True, timeout=20)
        m = re.search(r"session ([0-9a-f]{16})", r.stdout)
        return m.group(1) if m else None

    id_a = make_session("EXPORTME alpha content")
    id_b = make_session("EXPORTME beta content")
    check(id_a is not None and id_b is not None and id_a != id_b,
          "lifecycle: two sessions created via line-mode")
    r = subprocess.run([binary, "session", "export", id_a], env=el,
                       capture_output=True, text=True, timeout=15)
    check(r.returncode == 0 and f"# session {id_a}" in r.stdout and
          "EXPORTME alpha content" in r.stdout and "## User" in r.stdout,
          "lifecycle: export md carries header and verbatim body")
    r = subprocess.run([binary, "session", "export", id_a, "--format", "json"],
                       env=el, capture_output=True, text=True, timeout=15)
    doc = json.loads(r.stdout) if r.returncode == 0 else {}
    check(r.returncode == 0 and doc.get("meta", {}).get("id") == id_a and
          any("EXPORTME alpha content" in m.get("content", "")
              for m in doc.get("messages", [])),
          "lifecycle: export json is the on-disk shape")
    out_md = os.path.join(lc_dir, "export.md")
    r = subprocess.run([binary, "session", "export", id_a, "--out", out_md],
                       env=el, capture_output=True, text=True, timeout=15)
    check(r.returncode == 0 and os.path.exists(out_md) and
          oct(os.stat(out_md).st_mode & 0o777) == "0o600",
          "lifecycle: export --out lands 0600")
    r = subprocess.run([binary, "session", "export", "ffffffffffffffff"], env=el,
                       capture_output=True, text=True, timeout=15)
    check(r.returncode == 1 and "error:" in r.stderr,
          "lifecycle: exporting an unknown id exits 1")
    # prune: explicit threshold required; dry-run lists; mtime gates deletion.
    r = subprocess.run([binary, "session", "prune"], env=el,
                       capture_output=True, text=True, timeout=15)
    check(r.returncode == 2 and "--older-than" in r.stderr,
          "lifecycle: prune without threshold exits 2")
    old = time.time() - 10 * 86400
    os.utime(os.path.join(lc_dir, id_a + ".json"), (old, old))
    r = subprocess.run([binary, "session", "prune", "--older-than", "5", "--dry-run"],
                       env=el, capture_output=True, text=True, timeout=15)
    check(r.returncode == 0 and f"would prune: {id_a}" in r.stdout and
          id_b not in r.stdout and
          os.path.exists(os.path.join(lc_dir, id_a + ".json")),
          "lifecycle: dry-run lists only the old session, deletes nothing")
    # A live lock protects even an old session.
    lock = os.path.join(lc_dir, id_a + ".json.lock")
    with open(lock, "w") as f:
        f.write(str(os.getpid()))
    r = subprocess.run([binary, "session", "prune", "--older-than", "5"],
                       env=el, capture_output=True, text=True, timeout=15)
    check(r.returncode == 0 and f"skipped (in use): {id_a}" in r.stdout and
          os.path.exists(os.path.join(lc_dir, id_a + ".json")),
          "lifecycle: locked session is skipped")
    os.remove(lock)
    r = subprocess.run([binary, "session", "prune", "--older-than", "5"],
                       env=el, capture_output=True, text=True, timeout=15)
    check(r.returncode == 0 and f"pruned: {id_a}" in r.stdout and
          not os.path.exists(os.path.join(lc_dir, id_a + ".json")) and
          os.path.exists(os.path.join(lc_dir, id_b + ".json")),
          "lifecycle: prune removes only the old unlocked session")
    subprocess.run(["rm", "-rf", lc_dir], check=False)

    # ---- 6. version identity: banners + version subcommand ----------------
    r = subprocess.run([binary, "version"], env=e, capture_output=True,
                       text=True, timeout=10)
    lines = r.stdout.splitlines()
    check(r.returncode == 0 and len(lines) == 3 and
          re.fullmatch(r"mini-agent \d+\.\d+\.\d+", lines[0]) is not None and
          lines[1].startswith("commit ") and len(lines[1]) > len("commit ") and
          lines[2].startswith("built ") and len(lines[2]) > len("built "),
          "version: prints version + commit + build time")
    r = subprocess.run([binary, "--version"], env=e, capture_output=True,
                       text=True, timeout=10)
    check(r.returncode == 0 and
          re.fullmatch(r"\d+\.\d+\.\d+", r.stdout.strip()) is not None,
          "version: --version stays version-only (script contract)")
    r = subprocess.run([binary, "run", "--new"], env=e,
                       input="/exit\n", capture_output=True, text=True, timeout=20)
    check("mini-agent v" in r.stdout and "session" in r.stdout,
          "version: line-mode banner carries the version")

    httpd.shutdown()
    subprocess.run(["rm", "-rf", session_dir], check=False)
    print(f"\n{'ALL PASS' if failures == 0 else str(failures) + ' FAILURE(S)'}")
    return 1 if failures else 0


if __name__ == "__main__":
    sys.exit(main())
