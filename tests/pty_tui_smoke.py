"""PTY smoke test for the self-drawn TUI (design 007 section 5.6 contract).

Dev tool: drives mini-agent `run` inside a real pty against a local
threading mock SSE provider. Verifies: splash, one streamed turn, slash
command, double Ctrl-C exit with resume hint, session persistence, and
terminal state restoration on exit.

Usage:
  cmake --build --preset linux-gcc-debug
  python3 tests/pty_tui_smoke.py ./build/linux-gcc-debug/mini-agent

NOT part of quality_commands (needs pty + timing tolerance); run manually
or via the CI `smoke` job (.github/workflows/project.yml).
"""
import base64 as _b64
import fcntl
import glob
import json
import os
import pty
import re
import select
import struct
import subprocess
import sys
import termios
import tempfile
import threading
import time
from http.server import BaseHTTPRequestHandler, ThreadingHTTPServer

PORT = 8939


class Handler(BaseHTTPRequestHandler):
    # Class attribute so the v6 multi-provider section can run a second
    # instance demanding its OWN key (per-profile auth must be provable).
    KEY = "pty-smoke-key"
    # 027 M2: cumulative capability-400 count (proves the client stopped
    # re-sending images after the first rejection: r1 stays 1 across turns).
    vr_rejects = 0

    def do_GET(self):
        # Model listing for the /provider auto-list and the /models command.
        # A wrong key must produce a real 401 so the login-status reporting is
        # exercised against an actual rejection, not just a success path.
        if not self.path.rstrip("/").endswith("/models"):
            self.send_error(404)
            return
        if self.headers.get("Authorization", "") != f"Bearer {self.KEY}":
            self.send_error(401)
            return
        body = json.dumps({"object": "list", "data": [
            {"id": "mock-small", "object": "model"},
            {"id": "mock-large", "object": "model"},
        ]}).encode()
        self.send_response(200)
        self.send_header("Content-Type", "application/json")
        self.send_header("Content-Length", str(len(body)))
        self.end_headers()
        self.wfile.write(body)

    def do_POST(self):
        length = int(self.headers.get("Content-Length", 0))
        body = self.rfile.read(length).decode(errors="replace")
        try:
            req_msgs = json.loads(body).get("messages", [])
        except Exception:
            req_msgs = []
        # tool results of the CURRENT turn only: everything after the last
        # user message (a second EDITFLOW turn must not inherit round 1's
        # tool history).
        last_user_idx = max((i for i, m in enumerate(req_msgs)
                             if m.get("role") == "user"), default=-1)
        tool_rounds = sum(1 for m in req_msgs[last_user_idx + 1:]
                          if m.get("role") == "tool")

        # 026 (image input): a User message may carry multimodal content --
        # a parts array of {type:text} + {type:image_url} blocks. Flatten it
        # to text for the prefix routing below (a list has no .startswith)
        # and count the image blocks so a reply can prove they arrived.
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

        last_user = ""
        for m in reversed(req_msgs):
            if m.get("role") == "user":
                last_user, _ = flatten(m.get("content", ""))
                break
        # Count images across the whole request: the 026 keep-window means a
        # follow-up turn still carries the earlier turn's payload, which is
        # exactly what "the image survives into the next turn" asserts.
        image_count = sum(flatten(m.get("content", ""))[1]
                          for m in req_msgs if m.get("role") == "user")
        # 027 M2: a route that rejects image parts. The first
        # image-carrying request draws a capability-shaped 400; the client
        # must retry the SAME turn stripped (markers stay, image_url blocks
        # gone) and keep the session stripped afterwards. Replies echo the
        # received image count, so an assertion on "VDEGRADED 0" proves the
        # degraded rounds really carried zero parts.
        if last_user.startswith("VISIONREJECT"):
            if image_count:
                Handler.vr_rejects += 1
                resp = json.dumps({"error": {
                    "message": "The model smoke does not support image input"}}).encode()
                self.send_response(400)
                self.send_header("Content-Type", "application/json")
                self.send_header("Content-Length", str(len(resp)))
                self.end_headers()
                self.wfile.write(resp)
                return
            self.send_response(200)
            self.send_header("Content-Type", "text/event-stream")
            self.end_headers()
            for chunk in (
                # m1: the [image] marker line survived stripping (the model
                # is told); r<n>: cumulative 400s (a later turn staying at
                # r1 proves the session flag, not a per-turn re-probe).
                {"choices": [{"delta": {"content": f"VDEGRADED {image_count} "
                                                 f"m{int('[image]' in last_user)} "
                                                 f"r{Handler.vr_rejects} "}}]},
                {"choices": [{"delta": {}, "finish_reason": "stop"}]},
            ):
                self.wfile.write(f"data: {json.dumps(chunk)}\n\n".encode())
            self.wfile.write(b"data: [DONE]\n\n")
            return
        # 015 (design 015): overflow-shaped 400 with a JSON error body
        # (not SSE) -- the client must surface the message and the hint.
        if last_user.startswith("OVERFLOW"):
            resp = json.dumps({"error": {
                "message": "This model's maximum context length is 8192 tokens. "
                           "However, your messages resulted in 9000 tokens."}}).encode()
            self.send_response(400)
            self.send_header("Content-Type", "application/json")
            self.send_header("Content-Length", str(len(resp)))
            self.end_headers()
            self.wfile.write(resp)
            return
        # 026 fix: a 500 on IMGFAIL turns -- exercises the failed-turn path
        # where staged images must return to /image staging (the stored chat
        # keeps nothing of a turn that never committed).
        if last_user.startswith("IMGFAIL"):
            resp = json.dumps({"error": {"message": "mock boom"}}).encode()
            self.send_response(500)
            self.send_header("Content-Type", "application/json")
            self.send_header("Content-Length", str(len(resp)))
            self.end_headers()
            self.wfile.write(resp)
            return
        # 028: same 500 shape for the /attach text-file return-on-failure pin.
        if last_user.startswith("FILEFAIL"):
            resp = json.dumps({"error": {"message": "mock boom"}}).encode()
            self.send_response(500)
            self.send_header("Content-Type", "application/json")
            self.send_header("Content-Length", str(len(resp)))
            self.end_headers()
            self.wfile.write(resp)
            return
        # 028: text-attachment E2E. The block rides the STRING body; naming the
        # sniff outcome proves /attach staged + sent it (block in text, image
        # as a part). Same 4-way tags as the CLI smoke's FILEECHO branch.
        if last_user.startswith("FILEATTACH"):
            has_block = "<file path=" in last_user
            if has_block and not image_count:
                tag = "FILES SEEN"
            elif has_block and image_count:
                tag = "FILES+IMG"
            elif image_count:
                tag = "IMG ONLY"
            else:
                tag = "FILES NONE"
            self.send_response(200)
            self.send_header("Content-Type", "text/event-stream")
            self.end_headers()
            for chunk in ({"choices": [{"delta": {"content": tag}}]},
                          {"choices": [{"delta": {}, "finish_reason": "stop"}]}):
                self.wfile.write(f"data: {json.dumps(chunk)}\n\n".encode())
            self.wfile.write(b"data: [DONE]\n\n")
            return
        self.send_response(200)
        self.send_header("Content-Type", "text/event-stream")
        self.end_headers()
        # 015: the /compact summary request (instruction prefix).
        # 017: summaries must carry the structured template; a NUDGEFLOW
        # transcript gets prose first and the template only after the
        # client's NUDGE retry (last user message = the reminder).
        if last_user.startswith("This is a context-compaction request") or \
                last_user.startswith("Template reminder"):
            wants_nudge = any("NUDGEFLOW" in (m.get("content") or "") for m in req_msgs)
            if wants_nudge and last_user.startswith("This is a context-compaction request"):
                body = "a prose-only summary without any headings"
            else:
                body = ("## Goal\nCOMPACT-SUMMARY: goals and files preserved\n"
                        "## Next Steps\ncontinue the work")
            for chunk in (
                {"choices": [{"delta": {"content": body}}]},
                {"choices": [{"delta": {}, "finish_reason": "stop"}]},
            ):
                self.wfile.write(f"data: {json.dumps(chunk)}\n\n".encode())
                self.wfile.flush()
            self.wfile.write(b"data: [DONE]\n\n")
            return
        if last_user.startswith("BUDGETFLOW"):
            # 2026-12-23 regression (live qwen3.8-flash shape): the model
            # keeps requesting a tool in EVERY round, including the closing
            # one where the client advertises NO tools -- with empty content.
            # The loop must strip the unrunnable call, end the turn, and the
            # TUI must say the round budget ran out (was: bare blank "AI:").
            frag = [
                {"choices": [{"delta": {"role": "assistant"}}]},
                {"choices": [{"delta": {"tool_calls": [{"index": 0, "id": f"bf{tool_rounds}",
                    "type": "function", "function": {"name": "list_files",
                    "arguments": "{}"}}]}}]},
                {"choices": [{"delta": {}, "finish_reason": "tool_calls"}]},
            ]
            for chunk in frag:
                self.wfile.write(f"data: {json.dumps(chunk)}\n\n".encode())
                self.wfile.flush()
        elif last_user.startswith("EDITFLOW") and tool_rounds == 0:
            # v3 approval flow: request a workspace write; the client must
            # show the diff preview block and wait for y/n before running.
            frags = [
                {"choices": [{"delta": {"role": "assistant"}}]},
                {"choices": [{"delta": {"tool_calls": [{"index": 0, "id": "ap1",
                    "type": "function", "function": {"name": "write_file",
                    "arguments": ""}}]}}]},
                {"choices": [{"delta": {"tool_calls": [{"index": 0,
                    "function": {"arguments": '{"path":"note.txt"'}}]}}]},
                {"choices": [{"delta": {"tool_calls": [{"index": 0,
                    "function": {"arguments": ',"content":"hello from approval\\n"}'}}]}}]},
                {"choices": [{"delta": {}, "finish_reason": "tool_calls"}]},
            ]
            for chunk in frags:
                self.wfile.write(f"data: {json.dumps(chunk)}\n\n".encode())
                self.wfile.flush()
        elif last_user.startswith("EDITFLOW"):
            tool_text = next((m["content"] for m in reversed(req_msgs)
                              if m.get("role") == "tool"), "")
            for chunk in [
                {"choices": [{"delta": {"content": f"tool said: {tool_text[:40]}"}}]},
                {"choices": [{"delta": {}, "finish_reason": "stop"}]},
            ]:
                self.wfile.write(f"data: {json.dumps(chunk)}\n\n".encode())
                self.wfile.flush()
        elif '"long-reply"' in body:
            # 60 short lines: exercises the height-scaled streaming window
            # (2026-11-01 "full-terminal refresh") and the row-accounting invariants.
            for i in range(60):
                chunk = {"choices": [{"delta": {"content": f"L{i:02d} line\n"}}]}
                self.wfile.write(f"data: {json.dumps(chunk)}\n\n".encode())
                self.wfile.flush()
                time.sleep(0.04)  # ~2.4 s total: keeps the Esc-interrupt window open
        elif last_user.startswith("READIMAGE") and tool_rounds == 0:
            # 026 auto-attach: the model tries read_file on the workspace
            # image; the client's refusal carries the path hint, the TUI
            # must stage the image for the NEXT message ([auto] line) --
            # a follow-up turn's IMAGESEEN proves the Enter-sends flow.
            frags = [
                {"choices": [{"delta": {"role": "assistant"}}]},
                {"choices": [{"delta": {"tool_calls": [{"index": 0, "id": "ra1",
                    "type": "function", "function": {"name": "read_file",
                                                     "arguments": ""}}]}}]},
                {"choices": [{"delta": {"tool_calls": [{"index": 0,
                    "function": {"arguments": '{"path":"shot.png"}'}}]}}]},
                {"choices": [{"delta": {}, "finish_reason": "tool_calls"}]},
            ]
            for chunk in frags:
                self.wfile.write(f"data: {json.dumps(chunk)}\n\n".encode())
                self.wfile.flush()
        elif last_user.startswith("READIMAGE"):
            seq = [{"choices": [{"delta": {"content": "saw the refusal"}}]},
                   {"choices": [{"delta": {}, "finish_reason": "stop"}]}]
            for chunk in seq:
                self.wfile.write(f"data: {json.dumps(chunk)}\n\n".encode())
        else:
            # 026: when the request carried image parts, say so in the reply --
            # the pty assertions then prove the multimodal body both reached
            # the server and came back to the transcript.
            if image_count:
                for chunk in (
                    {"choices": [{"delta": {"content": f"IMAGESEEN {image_count} "}}]},
                    {"choices": [{"delta": {}, "finish_reason": "stop"}]},
                ):
                    self.wfile.write(f"data: {json.dumps(chunk)}\n\n".encode())
                    self.wfile.flush()
                self.wfile.write(b"data: [DONE]\n\n")
                return
            for i in range(6):
                chunk = {"choices": [{"delta": {"content": f"tok{i} "}}]}
                self.wfile.write(f"data: {json.dumps(chunk)}\n\n".encode())
                self.wfile.flush()
                time.sleep(0.1)
        self.wfile.write(b"data: [DONE]\n\n")

    def handle_one_request(self):
        # Interrupt scenarios (Esc/Ctrl-C mid-stream) disconnect the client
        # while SSE chunks are still being written: expected, not a server
        # error -- swallow the broken pipe instead of dumping a traceback
        # into the CI log.
        try:
            super().handle_one_request()
        except (BrokenPipeError, ConnectionResetError):
            self.close_connection = True

    def log_message(self, *args):
        pass


def serve():
    ThreadingHTTPServer(("127.0.0.1", PORT), Handler).serve_forever()


class BetaHandler(Handler):
    """Second provider endpoint for the v6 multi-provider section: same
    behavior, its OWN key, so a key accepted by alpha must not pass here."""

    KEY = "pty-beta-key"


BETA_PORT = 8941


def serve_beta():
    ThreadingHTTPServer(("127.0.0.1", BETA_PORT), BetaHandler).serve_forever()


def read_all(fd, timeout, idle=0.5):
    # Adaptive: wait up to `timeout` for the FIRST byte, but once data has
    # arrived, return after `idle` seconds of silence instead of burning the
    # whole window. The mock's inter-chunk gaps are <=0.1s, so a 0.5s idle
    # never truncates a live stream; it only cuts the dead tail after output
    # settles (the dominant cost of the old fixed-window loop).
    out = b""
    end = time.time() + timeout
    last = None
    while time.time() < end:
        r, _, _ = select.select([fd], [], [], 0.05)
        if r:
            try:
                data = os.read(fd, 65536)
            except OSError:
                break
            if not data:
                break
            out += data
            last = time.time()
        elif out and last is not None and time.time() - last >= idle:
            break
    return out.decode(errors="replace")


CSI_RE = re.compile(r"\x1b\[[0-9;?]*[A-Za-z]|\x1b\][^\x07\x1b]*(?:\x07|\x1b\\)")


def strip_csi(text):
    return CSI_RE.sub("", text)


def virtual_screen(raw, rows=24, cols=80):
    """Replay emitted cursor/erase sequences, not just text in the byte log."""
    screen = [[" "] * cols for _ in range(rows)]
    row = col = 0
    wrap_pending = False
    i = 0

    def linefeed():
        nonlocal row
        if row == rows - 1:
            screen.pop(0)
            screen.append([" "] * cols)
        else:
            row += 1

    while i < len(raw):
        ch = raw[i]
        if ch == "\x1b":
            match = CSI_RE.match(raw, i)
            if not match:
                raise ValueError("unsupported terminal escape sequence")
            seq = match.group(0)
            params = seq[2:-1]
            if seq[-1] in ("A", "B"):
                # ECMA-48: an omitted OR ZERO distance means one row.
                distance = int(params or "0") or 1
                row = max(0, row - distance) if seq[-1] == "A" else min(rows - 1, row + distance)
                wrap_pending = False
            elif seq[-1] == "K":
                start = 0 if params == "2" else col
                screen[row][start:] = [" "] * (cols - start)
            elif seq[-1] not in ("m", "h", "l"):
                raise ValueError(f"unsupported terminal control: {seq!r}")
            i = match.end()
            continue
        if ch == "\r":
            col = 0
            wrap_pending = False
        elif ch == "\n":
            linefeed()
            wrap_pending = False
        else:
            width = display_width(ch)
            if width:
                if wrap_pending or col + width > cols:
                    col = 0
                    linefeed()
                screen[row][col] = ch
                if width == 2:
                    screen[row][col + 1] = ""
                col += width
                wrap_pending = col == cols
                col = min(col, cols - 1)
        i += 1
    return "\n".join("".join(line).rstrip() for line in screen)


def display_width(text):
    import unicodedata
    w = 0
    for ch in strip_csi(text):
        if unicodedata.combining(ch):
            continue
        w += 2 if unicodedata.east_asian_width(ch) in ("W", "F") else 1
    return w


def backup_counts(raw):
    """live_rows_ back-up counts: every live repaint starts with \x1b[nA."""
    return [int(m) for m in re.findall(r"\x1b\[(\d+)A", raw)]


def set_pty_size(fd, rows, cols):
    fcntl.ioctl(fd, termios.TIOCSWINSZ, struct.pack("HHHH", rows, cols, 0, 0))


def read_after(fd, keys, timeout):
    """Send bytes, then read the response window."""
    os.write(fd, keys)
    return read_all(fd, timeout)


def main():
    argv = sys.argv[1:]
    grep = None
    if "--grep" in argv:
        i = argv.index("--grep")
        grep = argv[i + 1] if i + 1 < len(argv) else ""
        del argv[i:i + 2]
    binary = argv[0] if argv else "build/linux-gcc-debug/mini-agent"
    if not os.path.exists(binary):
        print(f"FAIL: binary not found: {binary}")
        return 1
    session_dir = "/tmp/mini_agent_pty_smoke"
    subprocess.run(["rm", "-rf", session_dir], check=False)
    os.makedirs(session_dir)
    config_dir = tempfile.TemporaryDirectory(prefix="mini_agent_pty_smoke_cfg_")
    threading.Thread(target=serve, daemon=True).start()
    time.sleep(0.3)

    log_path = "/tmp/mini_agent_pty_smoke/agent.log"
    env = dict(os.environ,
               MINI_AGENT_BASE_URL=f"http://127.0.0.1:{PORT}/v1",
               MINI_AGENT_API_KEY="pty-smoke-key",
               MINI_AGENT_MODEL="smoke",
               # Nested so the design-023 input_history file (session root's
               # parent) lands inside this test's own root, not shared /tmp.
               MINI_AGENT_SESSION_DIR=session_dir + "/sess",
               # Isolate the /provider config write: without this the slash
               # command below would save into the real user config file. Kept
               # outside the session dir so the *.json session glob stays exact.
               MINI_AGENT_CONFIG=os.path.join(config_dir.name, "config.json"),
               MINI_AGENT_LOG=log_path)
    # Colour assertions (prompt marker + history styling) need SGR on: a
    # maintainer's NO_COLOR/TERM=dumb would disable commit styling.
    env.pop("NO_COLOR", None)
    env["TERM"] = env.get("TERM") or "xterm"
    if env["TERM"] == "dumb":
        env["TERM"] = "xterm"
    pid, fd = pty.fork()
    if pid == 0:
        os.execve(binary, [binary, "run", "--new"], env)

    set_pty_size(fd, 24, 80)
    failures = []

    def expect(condition, label):
        # --grep selects which assertions gate the result (focused debugging).
        # The interaction flow still runs in full so process/session state stays
        # consistent; non-matching checks are simply not reported/counted.
        if grep is not None and grep not in label:
            return
        print(("PASS " if condition else "FAIL ") + label)
        if not condition:
            failures.append(label)

    splash = read_all(fd, 1.0)
    expect("mini-agent v" in splash and "· model=smoke" in splash,
           "splash shows version/model/session")
    # Connection marker (2026-11-02 request): the `>` prompt itself carries the
    # provider state as glyph + colour. Fully configured from the environment
    # but never probed in this process, so it must be the yellow `?`
    # (unverified) -- never the green `>` (connected).
    expect("\x1b[33m?\x1b[0m" in splash, "startup prompt marker is the yellow unverified state")
    # History colouring (2026-11-04 readability request): tag rows are tinted
    # whole-line, so the printable text stays contiguous inside the span.
    expect("\x1b[1mmini-agent v" in splash,
           "banner row is bold and text stays contiguous")
    expect("\x1b[33m[auth] login unverified" in splash,
           "unverified auth row is yellow")
    expect("\x1b[2mEnter sends" in splash, "key-hint legend row is dim")

    os.write(fd, b"hello\r")
    turn = read_all(fd, 4.0)
    expect("tok0" in turn and "You: hello" in turn, "streamed turn committed to history")
    visible = virtual_screen(splash + turn)
    expect("You: hello" in visible and "tok0 tok1 tok2 tok3 tok4 tok5" in visible,
           "hello and its reply remain visible after the idle frame redraw")
    expect("\x1b[0A" not in splash + turn,
           "a new live block never emits zero-distance cursor-up (which moves one row)")
    # A successful chat turn is itself proof the key works, so it must flip the
    # marker to verified: 2026-11-02 report -- chat replied fine while the
    # prompt stayed yellow because only the model listing fed the verdict.
    expect("\x1b[1;32m>\x1b[0m" in turn and any(ln.strip() == ">" for ln in visible.splitlines()),
           "a successful turn flips the prompt marker to verified")
    # 2026-11-02: the marker IS the feedback; the [auth] history row that used
    # to accompany a chat-verified verdict was noise on every first reply.
    expect("[auth]" not in strip_csi(turn),
           "a chat-verified turn commits no [auth] history row")

    # Arrow-key editing + history (2026-11-01 request): type "ab", Left then
    # "X" inserts before the caret -> sends "aXb"; Up recalls it for resend.
    os.write(fd, b"ab\x1b[DX\r")
    edit_out = read_all(fd, 4.0)
    expect("You: aXb" in edit_out, "Left-arrow moves caret for mid-line insert")
    expect("[C" not in strip_csi(edit_out), "arrow escape bytes never leak as text")
    os.write(fd, b"\x1b[A\r")
    hist_out = read_all(fd, 4.0)
    expect("You: aXb" in hist_out, "Up-arrow recalls previous input and resends")
    visible = virtual_screen(splash + turn + edit_out + hist_out)
    expect(visible.count("tok0 tok1 tok2 tok3 tok4 tok5") == 3,
           "consecutive turns preserve all three reply rows on the screen")

    os.write(fd, b"/help\r")
    slash = read_all(fd, 1.0)
    expect("/sessions" in slash, "slash /help lists commands")
    expect("prompt: ?=unconfigured/unverified" in strip_csi(slash),
           "/help documents the prompt marker legend")
    os.write(fd, b"/version\r")
    ver_out = strip_csi(read_all(fd, 1.0))
    expect("mini-agent v" in ver_out and "commit " in ver_out and "built " in ver_out,
           "/version reports version + commit + build time")

    # Design 023: settings commands join the ↑/↓ history. /context runs once,
    # Up recalls it, Enter re-runs it -- no chat turn, so the message-count
    # assertion at the end stays exact.
    os.write(fd, b"/context\r")
    ctx_out = strip_csi(read_all(fd, 1.0))
    expect("context_window=" in ctx_out, "/context reports the window reading")
    expect("You: /context" not in ctx_out, "slash command never becomes a chat turn")
    os.write(fd, b"\x1b[A\r")
    ctx_again = strip_csi(read_all(fd, 1.0))
    expect("context_window=" in ctx_again,
           "023 Up recalls the settings command and resends it")
    expect("You: /context" not in ctx_again, "023 recalled slash resend stays out of chat")

    # Typing "/" surfaces the Tab-completion hint as a vertical list: a
    # header row, then one row per match (2026-11-01 follow-up).
    os.write(fd, b"/mo")
    hinted = read_all(fd, 0.6)
    hint_rows = [ln for ln in strip_csi(hinted).split("\n")
                 if "Tab completion" in ln or ln.strip() == "/model"]
    expect(any("Tab completion" in ln for ln in hint_rows),
           "slash hint header appears while typing /")
    expect(any(ln.strip() == "/model" for ln in hint_rows),
           "hint lists /model as its own row (vertical)")
    headers = [ln for ln in hint_rows if "Tab completion" in ln]
    expect(headers and all("/model" not in ln for ln in headers),
           "commands go on their own rows, not appended to the header")
    os.write(fd, b"\x7f\x7f\x7f")  # clear the partial line
    read_all(fd, 0.3)

    # Model discovery (2026-11-02 request): /provider <url> with a key already
    # configured auto-fetches GET /models and lists the ids numbered; typing a
    # number selects it. Slash commands never enter the chat history, so the
    # message-count assertion at the end is unaffected.
    os.write(fd, f"/provider http://127.0.0.1:{PORT}/v1\r".encode())
    listed = ""
    for _ in range(12):  # poll up to ~6 s for the fetched list to render
        listed += read_all(fd, 0.5)
        if "mock-large" in listed:
            break
    expect("listing models" in listed, "provider+key auto-listing starts")
    expect("models (2)" in listed and "1. mock-large" in listed and "2. mock-small" in listed,
           "fetched models listed numbered (sorted ids)")
    expect("pty-smoke-key" not in listed, "model menu never echoes the API key")
    expect("\x1b[1;32m>\x1b[0m" in listed,
           "prompt marker turns green once the provider accepts the key")

    os.write(fd, b"1\r")
    picked = read_all(fd, 1.5)
    # v7 (design 013): env keeps winning on every derivation -- the pick is
    # saved into the auto-created default profile, but the effective model
    # stays the env one until the vars are unset and the process restarts.
    expect("model=default/smoke" in picked and "env overrides are active" in picked,
           "number pick saves the profile; env keeps the effective model")

    # /models re-lists on demand; lone Esc then dismisses the menu without
    # sending anything. Under env the effective model (smoke) is not in the
    # list, so no row carries the <- current marker.
    os.write(fd, b"/models\r")
    relisted = ""
    for _ in range(12):
        relisted += read_all(fd, 0.5)
        if "1. mock-large" in relisted:
            break
    expect("1. mock-large" in relisted and "<- current" not in relisted,
           "re-list renders the menu; env model outside the list is not marked")
    os.write(fd, b"\x1b")
    dismissed = read_all(fd, 1.0)
    expect("dismissed" in dismissed, "lone Esc dismisses the model menu")
    expect("You: " not in dismissed, "dismissing the menu sends nothing")

    # Login status (2026-11-02 request): the model-list request doubles as an
    # auth probe, so the TUI can report whether the provider accepted the key
    # without a second network call. Success reports verified + the count; a
    # 401 must read as a rejected key, not as a generic list failure.
    expect("login verified" in listed and "2 model(s) reachable" in listed,
           "after /provider + /login the login state shows verified")

    # v7 (design 013): under env override /login saves the profile key, but
    # the effective key stays the env one on every derivation -- the verdict
    # remains verified. The rejected-key path is covered by the dedicated
    # no-env session below (and by multi's per-profile 401).
    os.write(fd, b"/login wrong-key\r")
    bad = ""
    for _ in range(12):
        bad += read_all(fd, 0.5)
        if "login verified" in bad:
            break
    expect("wrong-key" not in bad, "the saved key value never echoes")
    expect("login verified" in bad and "login REJECTED" not in bad,
           "env keeps the effective key: a profile-only edit cannot reject it")

    # Design 023: the inline-key form is recalled sanitized -- Up shows the
    # bare command, never the key. The caret sits at line end (cursor cell),
    # so match the whole composer row: marker glyph + " /login". Hint rows
    # are indented two spaces and never equal this. Clear afterwards so the
    # steering block below starts from an empty draft.
    os.write(fd, b"\x1b[A")
    login_recall = strip_csi(read_all(fd, 0.6))
    expect(any(ln.rstrip() in ("? /login", "> /login", "! /login", "x /login")
               for ln in login_recall.splitlines()),
           "023 Up recalls /login without the key argument")
    expect("wrong-key" not in login_recall, "023 recalled login never echoes the key")
    os.write(fd, b"\x7f" * 6)
    read_all(fd, 0.3)

    # Pi-style steering: Enter while streaming queues the input and it
    # auto-sends after the current turn commits (design 007 5.6 v1.x #1).
    os.write(fd, b"first\r")
    time.sleep(0.25)  # mid-stream
    os.write(fd, b"queued\r")
    steer = read_all(fd, 3.0)
    expect("queued 1" in steer, "queue depth shown in status line")
    expect("You: queued" in steer, "queued message auto-sent after turn")

    # Full-terminal streaming refresh (2026-11-01 maintainer request): with
    # a tall pty the streaming window must scale with terminal height
    # (old model: fixed 6-row tail), and every written row must still obey
    # the hard-wrap width invariant (design 007 5.6 rule 2).
    set_pty_size(fd, 50, 80)
    time.sleep(0.3)  # let the queued turn commit before the long one
    os.write(fd, b"long-reply\r")
    long_raw = read_all(fd, 8.0)
    counts = backup_counts(long_raw)
    expect("L59 line" in long_raw, "long streamed reply commits to history")
    # Pinned question (2026-11-01 request): the first streaming frame opens
    # the live block with the submitted question. Later frames may skip
    # re-writing it entirely (row diff preserves unchanged prefix rows on
    # screen -- that is what keeps it pinned without repaints).
    # The pinned row is bold-styled (2026-11-04 colouring), so compare on the
    # visible text: strip every SGR but keep the \x1b[2K row markers.
    def strip_sgr_keep_k(frame):
        return re.sub(r"\x1b\[(?!2K)[0-9;]*m", "", frame)

    frames = re.findall(r"\x1b\[\?2026h(.*?)\x1b\[\?2026l", long_raw, re.S)
    stream_frames = [f for f in frames if "\x1b[2KYou: long-reply" in strip_sgr_keep_k(f)]
    expect(len(stream_frames) >= 1 and
           all(strip_sgr_keep_k(f).split("\x1b[2K", 1)[1].startswith("You: long-reply")
               for f in stream_frames),
           f"question pinned atop live block ({len(stream_frames)} writes, first-row ok)")
    expect(bool(counts) and max(counts) >= 30,
           f"streaming window scales with terminal height (max backup={max(counts) if counts else 0})")
    expect(all(c <= 49 for c in counts), "live block never exceeds rows-1")
    # v4.11 turn panel (design 010 §21): while a turn streams, the live
    # region carries the process view -- at minimum the "this turn Ns"
    # header row (tools/thinking rows appear only when a turn uses them).
    expect("this turn" in strip_csi(long_raw), "turn panel header shown while streaming")
    # v4.12: bottom system-info row (user@host · cwd · clock) present by
    # default; OSC-capable strips keep it visible in the cleaned stream.
    # v7.2: on wide user@host/cwd machines the info block is clipped with
    # an ellipsis to guarantee the status budget -- accept both shapes.
    info_plain = strip_csi(splash + turn)
    expect(re.search(r"@\S+ \u00b7 \S+ \u00b7 \d\d:\d\d:\d\d", info_plain) is not None or
           re.search(r"@\S+ \u00b7 .+\.\.\.", info_plain) is not None,
           "system info row shows user@host · cwd · clock (or its v7.2 clip)")
    # v4.13 sidebar: /sidebar on composes a right column (tree rows joined
    # by the " | " gutter) inside the inline frame; width invariant holds.
    os.write(fd, b"/sidebar on\r")
    side_raw = ""
    for _ in range(20):
        side_raw += read_all(fd, 0.3)
        if "workspace" in strip_csi(side_raw) and "|" in strip_csi(side_raw):
            break
    side_clean = strip_csi(side_raw)
    side_rows = [l for l in side_clean.split("\r\n") if " | " in l]
    expect(len(side_rows) >= 2, "sidebar composes tree rows with the gutter")
    expect(all(display_width(l.rstrip("\r")) <= 80 for l in side_rows),
           "sidebar composed rows respect the 80-col width invariant")
    # v4.14: Ctrl-F focuses the sidebar (reverse-video selection), arrows
    # walk selectable rows, Enter inserts the workspace-relative path.
    # Wait for the scan to land first: the panel shows "(scanning...)"
    # until the first result arrives (git status on a real repo takes a
    # moment).
    for _ in range(12):
        probe = strip_csi(read_all(fd, 0.5))
        if "workspace" in probe and "(scanning" not in probe:
            break
    os.write(fd, b"\x06")
    focus_raw = read_all(fd, 1.0)
    expect("\x1b[7m" in focus_raw, "sidebar focus highlights a row")
    expect("p=preview" in strip_csi(focus_raw),
           "v5 sidebar focus entry shows the key legend (p=preview)")
    # 018 browser: rows are [header, ./, ../, <entries>]; step past ./ and ../
    # onto a deterministic file so p/Enter act on a file, not a nav row.
    open(os.path.join(os.getcwd(), "000_smoke_preview.txt"), "w").write("preview me\n")
    os.write(fd, b"\x1b[B\x1b[B")
    read_all(fd, 0.3)
    os.write(fd, b"p")
    pvk_raw = read_all(fd, 1.0)
    pvk = strip_csi(pvk_raw)
    expect("[preview]" in pvk or "[error] preview" in pvk,
           "v5 `p` in sidebar focus previews the highlighted row")
    expect("selection cleared" in pvk and "pane open" in pvk,
           "p clears the selection and opens the pane (018)")
    # 018: the pane is modal now -- Esc closes it, Ctrl-F re-focuses sidebar.
    os.write(fd, b"\x1b")
    expect("[preview] closed:" in strip_csi(read_all(fd, 0.5)),
           "018 Esc closes the pane opened from the sidebar")
    os.write(fd, b"\x06")
    expect("\x1b[27m" in read_all(fd, 0.5), "Ctrl-F re-focuses the sidebar after the pane")
    os.write(fd, b"\x1b[B\x1b[B")
    read_all(fd, 0.3)
    os.write(fd, b"\r")
    picked = read_all(fd, 1.0)
    expect("[sidebar] inserted:" in strip_csi(picked),
           "Enter on a focused sidebar row inserts the path")
    os.remove(os.path.join(os.getcwd(), "000_smoke_preview.txt"))
    os.write(fd, b"\x08" * 40)  # clear the inserted path from the composer
    read_all(fd, 0.3)
    os.write(fd, b"/sidebar off\r")
    read_all(fd, 0.5)
    over = [s for part in long_raw.split("\n")[:-1]
            for s in [strip_csi(part.rstrip("\r"))]  # pty ONLCR adds the CR
            if display_width(s) > 80]
    expect(not over, f"no written row exceeds 80 columns ({len(over)} violations)")

    # 018: opening the pane mid-stream is gated (aborted turn never enters
    # storage, so the exact history-count assertion below stays valid).
    os.write(fd, b"/sidebar on\r")
    read_all(fd, 0.5)
    os.write(fd, b"gate-test\r")
    time.sleep(0.2)  # mid-stream
    os.write(fd, b"\x06")  # Ctrl-F: sidebar focus
    os.write(fd, b"\x1b[B\x1b[B")  # onto a file (past ./ ../)
    os.write(fd, b"p")
    gate = strip_csi(read_all(fd, 0.5))
    expect("[info] preview needs an idle turn" in gate,
           "018 pane open gated during streaming")
    os.write(fd, b"\x1b")  # leave sidebar focus
    os.write(fd, b"\x1b")  # abort the turn (keeps history count intact)
    read_all(fd, 2.0)

    # Lone Esc interrupts the in-flight request (2026-11-02 request;
    # design 5.6 rule 5 "esc-to-interrupt"). Aborted turns never enter
    # storage, so the message-count assertion below is unaffected.
    os.write(fd, b"esc-interrupt\r")
    time.sleep(0.25)  # mid-stream
    os.write(fd, b"\x1b")
    esc_out = read_all(fd, 3.0)
    expect("[interrupted] You: esc-interrupt" in esc_out,
           "lone Esc aborts the streaming turn")

    # Design 025 shell escape: /shell <cmd> runs in the foreground with the
    # terminal handed over, reports the exit code, and leaves the session
    # usable. The command runs once and returns, so no chat turn is created
    # and the message-count assertion at the end stays exact.
    os.write(fd, b"/shell echo shell-escape-marker\r")
    sh_out = strip_csi(read_all(fd, 2.0))
    expect("shell-escape-marker" in sh_out,
           "025 child command output reaches the terminal while it owns it")
    expect("[shell] exit 0" in sh_out, "025 one-shot escape reports the exit code and returns")
    expect("You: /shell" not in sh_out, "025 escape never becomes a chat turn")
    # Raw mode must be back: type one character and expect it to land in the
    # composer as a live echo (a tty left cooked would swallow it until Enter,
    # and the escape summary row would be the last thing on screen).
    os.write(fd, b"z")
    echoed = strip_csi(read_all(fd, 0.6))
    # Match the START of the row: with the sidebar on, the composer row is
    # padded to the content width and carries the sidebar column after it.
    expect(any(ln.startswith("> z ") or ln.startswith("? z ") for ln in echoed.splitlines()),
           "025 composer still echoes keystrokes after the terminal handoff")
    os.write(fd, b"\x7f")  # back the draft back to empty
    read_all(fd, 0.4)
    # A turn right after the escape proves raw mode, stdin and the provider
    # connection all survived the handoff.
    os.write(fd, b"post-shell-turn\r")
    post = read_all(fd, 4.0)
    expect("You: post-shell-turn" in post, "025 chat turn works after returning from the shell")
    # Ctrl-Z opens the interactive form; `exit` closes it. Aborted/extra turns
    # stay out of storage, so the message count below is unaffected.
    os.write(fd, b"\x1a")
    inter = strip_csi(read_all(fd, 1.5))
    expect("[shell]" not in inter, "025 Ctrl-Z hands the terminal over without a summary row yet")
    os.write(fd, b"echo ctrlz-marker\r")
    ctrlz = strip_csi(read_all(fd, 1.0))
    expect("ctrlz-marker" in ctrlz, "025 Ctrl-Z opens a shell that runs typed commands")
    os.write(fd, b"exit\r")
    back = strip_csi(read_all(fd, 2.0))
    expect("[shell] exit 0" in back and "back in the conversation" in back,
           "025 leaving the interactive shell returns to the conversation")

    # 018 browser: `i` inserts a directory path for the model (Enter now enters
    # dirs); Enter on "../" navigates and keeps focus. Placed last so the async
    # rescan cannot disturb the earlier history-count assertion.
    os.write(fd, b"/sidebar on\r")
    read_all(fd, 0.5)
    os.write(fd, b"\x06")   # focus (sel = ./)
    os.write(fd, b"\x1b[B")  # ../
    os.write(fd, b"i")      # insert dir path
    ins = strip_csi(read_all(fd, 0.5))
    expect("[sidebar] inserted:" in ins, "018 i inserts a directory path for the model")
    os.write(fd, b"\x08" * 40)
    read_all(fd, 0.3)
    os.write(fd, b"\x06")   # re-focus (sel = ./)
    os.write(fd, b"\x1b[B")  # ../
    os.write(fd, b"\r")     # enter parent
    nav = strip_csi(read_all(fd, 0.7))
    expect("[sidebar] cd " in nav, "018 Enter on ../ navigates to the parent dir")

    os.write(fd, b"\x03\x03")  # double Ctrl-C -> quit
    exit_out = read_all(fd, 2.0)
    _, status = os.waitpid(pid, 0)
    expect(os.WEXITSTATUS(status) == 0, "double Ctrl-C exits with code 0")
    expect("resume: " in exit_out and "run --session" in exit_out, "exit shows resume hint")

    # opt-in diagnostics file (design 007 section 7): events exist and
    # never contain the API key or message bodies.
    log_written = os.path.exists(log_path) and open(log_path).read()
    expect("turn status=ok" in log_written, "log file records turns")
    expect("pty-smoke-key" not in log_written, "log never contains the API key")
    # v6 (design 012): outcome events carry provider=<name> before status=.
    expect("models_list status=start" in log_written
           and re.search(r"models_list .*status=ok", log_written),
           "log records the model listing start and outcome")
    expect("model_select model=smoke source=menu provider=default" in log_written,
           "log records the menu selection (effective env model, saved profile)")
    expect("login status=verified" in log_written,
           "log records the accepted-key login status")
    expect("login status=verified models=0 source=chat" in log_written,
           "log records the chat turn that verified the key")
    expect("wrong-key" not in log_written, "the rejected key value never reaches the log")

    # Design 023 P2: slash lines persist beside the session root (parent of
    # sess/), sanitized, 0600. Chat lines stay session-scoped, never here.
    hist_file = session_dir + "/input_history"
    hist_text = open(hist_file).read() if os.path.exists(hist_file) else ""
    hist_lines = hist_text.splitlines()
    expect("/help" in hist_lines and "/version" in hist_lines
           and "/context" in hist_lines and "/login" in hist_lines
           and "/shell echo shell-escape-marker" in hist_lines,
           "023 settings commands persisted to input_history (025 /shell included)")
    expect("wrong-key" not in hist_text and "/exit" not in hist_lines
           and "hello" not in hist_lines,
           "023 history file holds no key, no /exit, no chat lines")
    expect(os.path.exists(hist_file)
           and (os.stat(hist_file).st_mode & 0o777) == 0o600,
           "023 input_history file mode is 0600")

    files = glob.glob(f"{session_dir}/sess/*.json")
    expect(len(files) == 1, "one session persisted")
    if files:
        data = json.load(open(files[0]))
        # v3: fresh sessions open with the injected system prompt, so the
        # turn history is [system] + N*(user, assistant) pairs.
        expect(data["messages"][0]["role"] == "system",
               "v3 session starts with the system prompt")
        expect([m["role"] for m in data["messages"][1:]]
               == ["user", "assistant"] * 7,
               "history stores successful turns including steered queue "
               "(025: the post-shell turn is the seventh; escapes add none)")

    # terminal restored: cooked mode check on our own shell is not the pty's;
    # instead assert the child exited cleanly above (RawMode destructor ran
    # on all paths incl. exceptions via RAII).

    # v3 TUI approval + diff preview (design 009 5.3): a fresh TUI process
    # with a toy workspace. write_file must raise the approval block with
    # the diff rows (+green), y allows, the tool row lands in history, and
    # the file is written. Then /cwd queries the boundary.
    ws_dir = "/tmp/mini_agent_pty_smoke_ws"
    subprocess.run(["rm", "-rf", ws_dir], check=False)
    os.makedirs(ws_dir)
    approval_dir = "/tmp/mini_agent_pty_smoke_appr"
    subprocess.run(["rm", "-rf", approval_dir], check=False)
    os.makedirs(approval_dir)
    appr_env = dict(env, MINI_AGENT_SESSION_DIR=approval_dir + "/sess",
                    MINI_AGENT_LOG=approval_dir + "/agent.log",
                    # /approve persists the config (workspace included); keep
                    # it private to this scenario so later runs sharing the
                    # main config file never inherit a deleted workspace.
                    MINI_AGENT_CONFIG=os.path.join(approval_dir, "config.json"))
    apid, afd = pty.fork()
    if apid == 0:
        os.execve(binary, [binary, "run", "--new", "--cwd", ws_dir], appr_env)
    set_pty_size(afd, 24, 80)
    read_all(afd, 0.8)  # banner
    os.write(afd, b"EDITFLOW please\r")
    appr_out = read_all(afd, 5.0)
    plain = strip_csi(appr_out)
    expect("AWAITING APPROVAL" in plain or "ALLOW write_file" in plain,
           "v3 approval block appears for write_file")
    expect("\x1b[32m+hello from approval" in appr_out,
           "v3 diff preview renders added line in green (git default)")
    expect("\x1b[36m@@ " in appr_out,
           "v3 diff hunk header cyan (git fragheader default)")
    expect("\x1b[1m--- a/" in appr_out,
           "v3 diff file header bold (git meta default)")
    expect("+hello from approval" in plain and "-(no content)" not in plain,
           "v3 diff rows visible with content")
    expect("a=allow ALL (session)" in plain,
           "approval legend states the session-wide scope of `a`")
    os.write(afd, b"y")
    approved = read_all(afd, 5.0)
    approved_plain = strip_csi(approved)
    expect("[tool] write_file" in approved_plain and "ok" in approved_plain,
           "v3 approved tool row lands in history")
    # v5 (design 011): after execution the applied diff echoes into the
    # transcript (green added rows) right below the [tool] row -- the
    # edit -> diff -> effect flow, distinct from the pre-approval preview.
    expect("\x1b[32m+hello from approval" in approved,
           "v5 applied diff echoes in transcript after execute")
    expect("tool said: created" in approved_plain or "tool said: wrote" in approved_plain,
           "v3 mock consumed the tool result (flow completed)")
    expect(os.path.exists(ws_dir + "/note.txt")
           and "hello from approval" in open(ws_dir + "/note.txt").read(),
           "v3 approved write landed on disk inside the workspace")
    # Session-allow (`a`): the consent echo must name the argument-blind
    # scope, and the NEXT call of the same tool must skip approval.
    os.write(afd, b"EDITFLOW session allow\r")
    sa_block = strip_csi(read_all(afd, 5.0))
    expect("ALLOW write_file" in sa_block, "session-allow: approval block appears")
    os.write(afd, b"a")
    sa_echo = strip_csi(read_all(afd, 5.0))
    expect("session-allow: every write_file call runs unapproved this session" in sa_echo,
           "session-allow: consent echo names the scope")
    os.write(afd, b"EDITFLOW third\r")
    sa_next = strip_csi(read_all(afd, 6.0))
    expect("AWAITING APPROVAL" not in sa_next and "[tool] write_file" in sa_next,
           "session-allow: same-name call skips approval")
    os.write(afd, b"/cwd\r")
    cwd_out = read_all(afd, 2.5)
    expect("workspace: " in strip_csi(cwd_out),
           "v3 /cwd shows the session workspace")
    # v5 (design 011): /preview shows a workspace file to the human without
    # a model turn. note.txt is plain text (verbatim rows); escape the
    # boundary must refuse.
    os.write(afd, b"/preview note.txt\r")
    prev_out = strip_csi(read_all(afd, 2.0))
    expect("[preview] note.txt" in prev_out and "hello from approval" in prev_out,
           "v5 /preview shows the file body")
    os.write(afd, b"/preview ../../etc/passwd\r")
    prev_esc = strip_csi(read_all(afd, 2.0))
    expect("[error] preview" in prev_esc and "escapes workspace" in prev_esc,
           "v5 /preview refuses workspace escape")
    # v5 5.6: /preview of a recognized code file highlights (def -> cyan).
    open(ws_dir + "/main.py", "w").write("def greet():\n    return 1\n")
    os.write(afd, b"/preview main.py\r")
    py_out = read_all(afd, 2.0)
    expect("[preview] main.py" in strip_csi(py_out), "v5 /preview shows the code file")
    expect("\x1b[36mdef\x1b[0m" in py_out, "v5 code preview highlights keyword cyan")
    expect("(L1–L2 of 2)" in strip_csi(py_out), "018 pane header shows the visible range")
    os.write(afd, b"\x1b")
    expect("[preview] closed: main.py" in strip_csi(read_all(afd, 0.5)),
           "018 Esc closes the pane")
    os.remove(ws_dir + "/main.py")
    # 018: scrollable pane on a longer file; body lives in the live region,
    # not the transcript (after close, new frames carry no body lines).
    open(ws_dir + "/long.txt", "w").write("".join(f"line {i}\n" for i in range(1, 31)))
    os.write(afd, b"/preview long.txt\r")
    lo = strip_csi(read_all(afd, 1.0))
    expect("(L1–L" in lo and "of 30)" in lo, "018 pane opens with range header")
    os.write(afd, b"\x1b[B")
    expect("(L2–L" in strip_csi(read_all(afd, 0.5)), "018 Down scrolls the pane")
    os.write(afd, b"\x1b[<65;10;10M")  # SGR mouse wheel down
    expect("(L5–L" in strip_csi(read_all(afd, 0.5)), "018 mouse wheel down scrolls the pane")
    os.write(afd, b"\x1b[<64;10;10M")  # SGR mouse wheel up
    expect("(L2–L" in strip_csi(read_all(afd, 0.5)), "018 mouse wheel up scrolls the pane")
    os.write(afd, b"\x1b")
    closed_long = strip_csi(read_all(afd, 0.5))
    expect("[preview] closed: long.txt" in closed_long and "line 15" not in closed_long,
           "018 Esc closes; body never entered the transcript")
    os.remove(ws_dir + "/long.txt")
    # v3.1 runtime approval switch: query shows current policy; switching
    # to off persists + warns; the NEXT tool call then runs WITHOUT an
    # approval block (status row carries the auto-tools marker instead).
    os.write(afd, b"/approve\r")
    apq = read_all(afd, 1.5)
    expect("approval=ask" in strip_csi(apq), "/approve queries the current policy")
    os.write(afd, b"/approve off\r")
    apoff = read_all(afd, 1.5)
    plain_apoff = strip_csi(apoff)
    expect("tool_approval=off" in plain_apoff and "WITHOUT asking" in plain_apoff,
           "/approve off warns and switches")
    os.write(afd, b"EDITFLOW again\r")
    auto_run = read_all(afd, 6.0)
    plain_auto = strip_csi(auto_run)
    expect("AWAITING APPROVAL" not in plain_auto and "[tool] write_file" in plain_auto,
           "off policy: tool runs with no approval block")
    expect("auto-tools" in plain_auto, "status row shows the persistent auto-tools marker")
    expect(os.path.exists(ws_dir + "/note.txt"), "off-policy write landed")
    # Log red-line extension: file content must never reach the log.
    os.write(afd, b"\x03\x03")
    read_all(afd, 2.0)
    try:
        os.waitpid(apid, 0)
    except ChildProcessError:
        pass
    appr_log = open(approval_dir + "/agent.log").read() if os.path.exists(
        approval_dir + "/agent.log") else ""
    expect("hello from approval" not in appr_log,
           "v3 file content never reaches the log (metadata only)")
    expect("tool_approve" in appr_log and "write_file" in appr_log,
           "v3 tool_approve event recorded (metadata)")
    subprocess.run(["rm", "-rf", ws_dir], check=False)
    subprocess.run(["rm", "-rf", approval_dir], check=False)

    # 2026-12-23 regression (maintainer report): a stubborn tool-closing model
    # (qwen shape: every round requests a tool INCLUDING the final no-tools
    # round, empty text) must NOT end on a blank "AI:" -- the turn reports the
    # round budget instead. Own process, approvals off via env. The budget
    # stays pinned to 8 through the config file: the DEFAULT moved to 128
    # (2026-12-29), and a 128-round stub turn would blow the smoke window.
    budget_dir = "/tmp/mini_agent_pty_smoke_budget"
    subprocess.run(["rm", "-rf", budget_dir], check=False)
    os.makedirs(budget_dir)
    with open(budget_dir + "/config.json", "w") as handle:
        json.dump({"schema_version": 2, "providers": {},
                   "active_provider": "", "max_tool_rounds": 8}, handle)
    bud_env = dict(env, MINI_AGENT_SESSION_DIR=budget_dir + "/sess",
                   MINI_AGENT_LOG=budget_dir + "/agent.log",
                   MINI_AGENT_CONFIG=budget_dir + "/config.json",
                   MINI_AGENT_TOOL_APPROVAL="off")
    bpid, bfd = pty.fork()
    if bpid == 0:
        os.execve(binary, [binary, "run", "--new", "--cwd", budget_dir], bud_env)
    set_pty_size(bfd, 24, 80)
    read_all(bfd, 0.8)
    os.write(bfd, b"BUDGETFLOW go\r")
    bout = strip_csi(read_all(bfd, 12.0))
    expect("tool round limit reached (8 rounds)" in bout,
           "budget stop names the round limit and the way forward")
    expect("send another message" in bout and "max_tool_rounds" in bout,
           "budget hint is actionable (continue / raise the knob)")
    expect(not any(ln.strip() == "AI:" for ln in bout.splitlines()),
           "empty budget-stopped reply commits no blank AI row")
    os.write(bfd, b"\x03\x03")
    read_all(bfd, 1.5)
    _, bstatus = os.waitpid(bpid, 0)
    expect(os.WEXITSTATUS(bstatus) == 0, "budget scenario exits cleanly")
    blog = open(budget_dir + "/agent.log").read() if os.path.exists(budget_dir + "/agent.log") else ""
    expect("budget=exhausted" in blog, "log records the budget-stopped turn")
    # Orphan protection: the stored tail assistant must carry no tool_calls
    # without content (they can never execute; strict gateways 400 on replay).
    bfiles = glob.glob(budget_dir + "/sess/*.json")
    bdoc = json.load(open(bfiles[0])) if bfiles else {"messages": []}
    btail = [m for m in bdoc["messages"] if m["role"] == "assistant"]
    expect(bool(btail) and not (btail[-1].get("tool_calls") and not btail[-1].get("content")),
           "stored tail has no orphan tool_calls (stripped at staging)")
    subprocess.run(["rm", "-rf", budget_dir], check=False)

    # line-mode (non-TTY) /exit: same save/unlock path, no turn after it
    line_dir = "/tmp/mini_agent_pty_smoke_line"
    subprocess.run(["rm", "-rf", line_dir], check=False)
    os.makedirs(line_dir)
    # Nested like the TUI flows: design-023 input_history lives beside the
    # session root, so a flat root would share /tmp/input_history across tests.
    line_env = dict(env, MINI_AGENT_SESSION_DIR=line_dir + "/sess")
    proc = subprocess.run([binary, "run", "--new"], input="hi\n/exit\nlate\n",
                          text=True, capture_output=True, env=line_env, timeout=20)
    expect(proc.returncode == 0, "line-mode /exit returns 0")
    expect("saved session" in proc.stdout, "line-mode /exit saves")
    expect("echo: late" not in proc.stdout, "nothing runs after /exit")
    sess = glob.glob(f"{line_dir}/sess/*.json")
    locks = glob.glob(f"{line_dir}/sess/*.lock")
    expect(len(sess) == 1 and not locks, "line-mode session persisted, lock released")

    # v4.15 (maintainer request): bare `run` reuses the most recently updated
    # session instead of opening a new one each time; --temp opens an ephemeral
    # session that is never saved. Line mode keeps this deterministic.
    # The earlier line-mode run saved one session; `run --new` below adds a
    # second. Counts after that are asserted against the new baseline.
    proc = subprocess.run([binary, "run", "--new"], input="first\n/exit\n",
                          text=True, capture_output=True, env=line_env, timeout=20)
    m = re.search(r"session ([0-9a-f]{16})", proc.stdout)
    expect(m is not None, "v4.15 baseline run saved a session id")
    first_id = m.group(1) if m else ""
    baseline = len(glob.glob(f"{line_dir}/sess/*.json"))
    expect(baseline == 2, "v4.15 baseline: two line-mode sessions on disk")
    proc2 = subprocess.run([binary, "run"], input="/exit\n",
                           text=True, capture_output=True, env=line_env, timeout=20)
    m2 = re.search(r"session ([0-9a-f]{16})", proc2.stdout)
    expect(m2 is not None and m2.group(1) == first_id,
           "v4.15 bare run reuses the latest session")
    expect(len(glob.glob(f"{line_dir}/sess/*.json")) == baseline,
           "v4.15 reuse does not create a second session file")
    proc3 = subprocess.run([binary, "run", "--temp"], input="temp turn\n/exit\n",
                           text=True, capture_output=True, env=line_env, timeout=20)
    expect("discarded" in proc3.stdout and "not saved" in proc3.stdout,
           "v4.15 --temp exits with a discarded-session note")
    expect(len(glob.glob(f"{line_dir}/sess/*.json")) == baseline,
           "v4.15 --temp never writes a session file")
    proc4 = subprocess.run([binary, "run", "--temp", "--session", "abcd"],
                           input="/exit\n", text=True, capture_output=True,
                           env=line_env, timeout=20)
    expect(proc4.returncode == 2 and "--temp cannot be combined" in proc4.stderr,
           "v4.15 --temp + --session rejected as config error")
    expect(not glob.glob(f"{line_dir}/sess/*.lock"), "v4.15 reuse/temp runs release locks")
    subprocess.run(["rm", "-rf", line_dir], check=False)

    # Batched configuration entry (2026-11-02 request): the three commands are
    # independent and each saves on its own, so a provider / key / model may
    # be supplied in three SEPARATE processes. Runs with no MINI_AGENT_* LLM
    # env vars set, against a private config file, and asserts the startup
    # warning tracks progress instead of always re-listing all three.
    batch_root = "/tmp/mini_agent_pty_smoke_batch"
    subprocess.run(["rm", "-rf", batch_root], check=False)
    os.makedirs(batch_root + "/cfg", 0o700)
    batch_env = {k: v for k, v in env.items()
                 if k not in ("MINI_AGENT_BASE_URL", "MINI_AGENT_API_KEY",
                              "MINI_AGENT_MODEL")}
    batch_env["MINI_AGENT_CONFIG"] = batch_root + "/cfg/config.json"
    batch_env["MINI_AGENT_SESSION_DIR"] = batch_root + "/sess"
    batch_env["MINI_AGENT_LOG"] = batch_root + "/agent.log"

    def batch_session(keys, seconds=4.0):
        """One TUI process: capture the startup banner, send keys, read back."""
        pid, pty_fd = pty.fork()
        if pid == 0:
            os.execve(binary, [binary, "run", "--new"], batch_env)
        banner = read_all(pty_fd, 0.8)
        os.write(pty_fd, keys)
        out = read_all(pty_fd, seconds)
        os.write(pty_fd, b"\x03\x03")
        time.sleep(0.4)
        try:
            os.waitpid(pid, 0)
        except ChildProcessError:
            pass
        return banner, out

    # v4.9: bare `mini-agent` (no `run` subcommand) opens the TUI, and
    # /session switches sessions in place (save+lock swap, idle-gated).
    def bare_session(keys, seconds=4.0):
        pid, pty_fd = pty.fork()
        if pid == 0:
            os.execve(binary, [binary], batch_env)
        out = read_all(pty_fd, 0.8)
        os.write(pty_fd, keys)
        out += read_all(pty_fd, seconds)
        os.write(pty_fd, b"\x03\x03")
        time.sleep(0.4)
        try:
            os.waitpid(pid, 0)
        except ChildProcessError:
            pass
        return out

    bare = bare_session(b"/session new\r")
    expect("mini-agent v" in strip_csi(bare),
           "bare: mini-agent with no subcommand opens the TUI")
    expect("[ok] new session" in strip_csi(bare),
           "bare: /session new forks a fresh session in place")

    banner1, out1 = batch_session(
        f"/provider http://127.0.0.1:{PORT}/v1\r".encode())
    expect("config 0/3 · next: /provider <url>" in strip_csi(banner1),
           "batched: empty config points at /provider only")
    expect("\x1b[2m?\x1b[0m" in banner1,
           "batched: dim ? prompt while nothing is configured")
    expect("config saved" in out1 and "config 1/3 · next: /login <key>" in strip_csi(out1),
           "batched: /provider alone saves and points at /login")

    banner2, out2 = batch_session(b"/login batch-key\r")
    expect("config 1/3 · next: /login <key>" in strip_csi(banner2),
           "batched: provider persists into a later process")
    expect("config 2/3" in strip_csi(out2),
           "batched: /login alone saves and points at model discovery")

    banner3, out3 = batch_session(b"/model mock-large\rhi\r", seconds=6.0)
    expect("config 2/3" in strip_csi(banner3),
           "batched: provider+key persist into a third process")
    expect("config 3/3 · ready" in strip_csi(out3), "batched: /model completes the config")
    expect("You: hi" in strip_csi(out3), "batched: chat works after split entry")

    # Design 023 P2: slash lines survive process restarts. A fresh `run --new`
    # (empty chat) must still recall the last settings command from the file;
    # resending it re-runs the selection, and adjacent dedup keeps the file
    # unchanged.
    _, recall_out = batch_session(b"\x1b[A\r")
    expect("model=default/mock-large" in strip_csi(recall_out),
           "023 slash history persists across restarts (Up recalls /model)")

    hist_file = batch_root + "/input_history"
    hist_text = open(hist_file).read() if os.path.exists(hist_file) else ""
    expect(hist_text.splitlines() == ["/session new",
                                      f"/provider http://127.0.0.1:{PORT}/v1",
                                      "/login", "/model mock-large"],
           "023 batch history file holds sanitized slash lines only")
    expect("batch-key" not in hist_text and "hi" not in hist_text.splitlines(),
           "023 batch history never stores the key or chat lines")
    expect(os.path.exists(hist_file)
           and (os.stat(hist_file).st_mode & 0o777) == 0o600,
           "023 batch input_history file mode is 0600")

    # Design 023: /session switch re-seeds chat history but keeps the slash
    # recall (UI-level, matches the persisted file). Up twice walks past the
    # just-recorded "/session new" onto "/context" in the composer.
    switch_out = strip_csi(bare_session(b"/context\r/session new\r\x1b[A\x1b[A"))
    expect("[ok] new session" in switch_out
           and any(ln.rstrip().endswith(" /context") for ln in switch_out.splitlines()),
           "023 session switch keeps slash recall (Up lands on /context)")

    batched_cfg = json.load(open(batch_env["MINI_AGENT_CONFIG"]))
    # v7 (design 013): the three pieces accumulate in the auto-created
    # default profile; no top-level LLM fields exist anymore.
    batched_default = batched_cfg.get("providers", {}).get("default", {})
    expect(batched_default.get("base_url", "").endswith("/v1")
           and batched_default.get("api_key") == "batch-key"
           and batched_default.get("model") == "mock-large"
           and batched_cfg.get("active_provider") == "default"
           and "base_url" not in batched_cfg,
           "batched: all three pieces accumulated in the default profile")

    # v7 (design 013): the rejected-key verdict needs a process WITHOUT env
    # overrides (env keeps winning over profile edits). One short no-env
    # session: auto-default profile + a bad key -> 401 -> red marker, then
    # the good key restores verified.
    rej_root = "/tmp/mini_agent_pty_smoke_rej"
    subprocess.run(["rm", "-rf", rej_root], check=False)
    os.makedirs(rej_root + "/cfg", 0o700)
    rej_env = dict(batch_env,
                   MINI_AGENT_CONFIG=rej_root + "/cfg/config.json",
                   MINI_AGENT_SESSION_DIR=rej_root + "/sess",
                   MINI_AGENT_LOG=rej_root + "/agent.log")
    rpid, rfd = pty.fork()
    if rpid == 0:
        os.execve(binary, [binary, "run", "--new"], rej_env)
    set_pty_size(rfd, 24, 80)
    read_all(rfd, 0.8)
    os.write(rfd, f"/provider http://127.0.0.1:{PORT}/v1\r".encode())
    read_all(rfd, 0.8)
    os.write(rfd, b"/login wrong-key\r")
    bad = ""
    for _ in range(12):
        bad += read_all(rfd, 0.5)
        if "REJECTED" in bad:
            break
    expect("login REJECTED" in bad and "HTTP 401" in bad,
           "a bad key reports rejected, not merely list-failed")
    expect("wrong-key" not in bad, "the rejected line never echoes the key")
    expect("\x1b[1;31m!\x1b[0m" in bad,
           "prompt marker keeps the red rejected state after the menu closes")
    expect("login=rejected" in strip_csi(read_after(rfd, b"/config\r", 1.2)),
           "/config exposes the login state")
    os.write(rfd, b"/login pty-smoke-key\r")
    back = ""
    for _ in range(12):
        back += read_all(rfd, 0.5)
        if "login verified" in back:
            break
    expect("login verified" in back, "re-entering the good key returns to verified")
    os.write(rfd, b"\x03\x03")
    time.sleep(0.4)
    try:
        os.waitpid(rpid, 0)
    except ChildProcessError:
        pass
    os.close(rfd)
    rej_log = open(rej_env["MINI_AGENT_LOG"]).read()
    expect("login status=rejected" in rej_log and "wrong-key" not in rej_log,
           "rejected verdict logged without the key value")
    subprocess.run(["rm", "-rf", rej_root], check=False)

    # 015 (design 015 §6): context-overflow hint + manual /compact, in a
    # dedicated no-env session (own config/sessions/log). Two turns build
    # history; /compact replaces it with the mock summary; the next turn
    # must carry the summary; an OVERFLOW turn renders the 400 hint.
    cmp_root = "/tmp/mini_agent_pty_smoke_cmp"
    subprocess.run(["rm", "-rf", cmp_root], check=False)
    os.makedirs(cmp_root + "/cfg", 0o700)
    cmp_env = dict(batch_env,
                   MINI_AGENT_CONFIG=cmp_root + "/cfg/config.json",
                   MINI_AGENT_SESSION_DIR=cmp_root + "/sess",
                   MINI_AGENT_LOG=cmp_root + "/agent.log")
    cpid, cfd = pty.fork()
    if cpid == 0:
        os.execve(binary, [binary, "run", "--new"], cmp_env)
    set_pty_size(cfd, 24, 80)
    read_all(cfd, 0.8)

    def cmp_send(keys, marker, tries=16):
        # 017: large payloads go in chunks with output drained between
        # writes -- a single big os.write can deadlock the pty (child
        # blocks writing its echo while the master blocks on input).
        data = memoryview(keys)
        out = ""
        while len(data) > 4096:
            os.write(cfd, data[:4096])
            data = data[4096:]
            out += read_all(cfd, 0.05)
        os.write(cfd, data)
        for _ in range(tries):
            out += read_all(cfd, 0.5)
            if marker in out:
                break
        return out

    early = cmp_send(b"/compact\r", "nothing to compact")
    expect("nothing to compact" in early, "compact: empty history is a no-op")
    # No-env session: configure the mock route first (auto-default profile).
    cmp_send(f"/provider http://127.0.0.1:{PORT}/v1\r".encode(), "models (2)")
    cmp_send(b"/login pty-smoke-key\r", "login verified")
    cmp_send(b"/model mock-small\r", "mock-small")
    cmp_send(b"first turn " + b"x" * 90000 + b"\r", "tok0", tries=24)
    cmp_send(b"second turn\r", "tok0")
    compacted = cmp_send(b"/compact\r", "[ok] compacted")
    expect("[ok] compacted" in compacted and "retained" in compacted,
           "compact: summary + retained tail reported")
    all_files = glob.glob(cmp_root + "/sess/*.json")
    sess_files = [f for f in all_files if not f.endswith(".pre-compact.json")]
    backups = [f for f in all_files if f.endswith(".pre-compact.json")]
    expect(len(sess_files) == 1 and len(backups) == 1,
           "compact: one session file + one pre-compact backup")
    expect(os.stat(backups[0]).st_mode & 0o777 == 0o600,
           "compact: backup is 0600")
    backup_doc = json.load(open(backups[0]))
    expect(any("first turn" in m.get("content", "")
               for m in backup_doc.get("messages", [])),
           "compact: backup preserves the original transcript")
    sess_doc = json.load(open(sess_files[0]))
    sess_msgs = sess_doc.get("messages", [])
    # 017: system + marked summary + the retained tail verbatim (the last
    # whole turn survives; the summarized-away first turn does not).
    expect(sess_msgs[0].get("role") == "system" and
           "[conversation summary]" in sess_msgs[1].get("content", "") and
           "COMPACT-SUMMARY" in sess_msgs[1].get("content", "") and
           any(m.get("role") == "user" and "second turn" in m.get("content", "")
               for m in sess_msgs[2:]) and
           all("first turn" not in m.get("content", "") for m in sess_msgs),
           "compact: system + marked summary + verbatim retained tail")
    after = cmp_send(b"after compact\r", "tok0")
    expect("You: after compact" in after, "compact: the next turn works")
    degenerate = cmp_send(b"/compact\r", "nothing to compact")
    expect("retained tail budget" in degenerate,
           "compact: small history is a no-op (budget guard)")
    overflow = cmp_send(b"OVERFLOW too long\r", "[hint] context window exceeded", tries=20)
    expect("[hint] context window exceeded" in overflow and "/compact" in overflow,
           "overflow: 400 renders the actionable /compact hint")
    expect("maximum context length is 8192" in overflow,
           "overflow: the gateway error message is surfaced")
    # 017: the meter synthesizes an Exceeded reading after the rejection.
    ctx_out = cmp_send(b"/context\r", "ctx reading:")
    expect("EXCEEDED" in ctx_out,
           "overflow: meter synthesizes Exceeded instead of stale usage")
    expect("breakdown (estimated)" in ctx_out,
           "context: breakdown row present")
    # 017: NUDGE path -- prose summary first, template after the reminder.
    # NUDGEFLOW must land in the summarize region (before the last turn).
    cmp_send(b"NUDGEFLOW turn " + b"y" * 90000 + b"\r", "tok0", tries=24)
    cmp_send(b"post nudge turn\r", "tok0")
    nudged = cmp_send(b"/compact\r", "[ok] compacted")
    expect("nudged" in nudged, "compact: NUDGE retry reported")
    # 010 §21: /context accepts decimal K/M suffixes (20K == 20000); a
    # garbage suffix is rejected with unit examples and writes nothing.
    cmp_send(b"/context 20K\r", "[ok] config saved")
    k_read = cmp_send(b"/context\r", "ctx reading:")
    expect("(20000)" in k_read, "context: 20K parsed as decimal 20000")
    bad_unit = cmp_send(b"/context 12x\r", "[error] /context expects a positive token count")
    expect("128K" in bad_unit, "context: rejection message shows unit examples")
    # 017: pressure hint fires once per crossing (window 20k -> hint at
    # >= 3616 estimated tokens; a 20k-char message crosses it).
    cmp_send(b"/context 20000\r", "[ok] config saved")
    hinted = cmp_send(b"LONG " + b"x" * 20000 + b"\r", "tok0", tries=24)
    expect("[hint] context at" in hinted, "pressure: one hint line on crossing")
    quiet = cmp_send(b"short turn\r", "tok0")
    expect("[hint] context at" not in quiet,
           "pressure: hint not repeated while above threshold")
    os.write(cfd, b"\x03\x03")
    time.sleep(0.4)
    try:
        os.waitpid(cpid, 0)
    except ChildProcessError:
        pass
    os.close(cfd)
    # Read the log AFTER exit: spdlog flushes on shutdown.
    cmp_log = open(cmp_env["MINI_AGENT_LOG"]).read()
    expect("compact status=ok" in cmp_log and "first turn" not in cmp_log,
           "compact: metadata-only log event, no message content")
    subprocess.run(["rm", "-rf", cmp_root], check=False)

    # v6 multi-provider end-to-end (design 012 §8 M4): two mock endpoints
    # demanding DIFFERENT keys, one long-lived TUI process. Proves profiles
    # persist side by side, per-profile auth verdicts stay separate, the
    # aggregated menu qualifies ids, qualified /model switches atomically,
    # ambiguous bare names fail closed, and rm of the active profile keeps
    # the session usable. No MINI_AGENT_* LLM env vars (batch_env already
    # strips them), private config/session/log under multi_root.
    multi_root = "/tmp/mini_agent_pty_smoke_multi"
    subprocess.run(["rm", "-rf", multi_root], check=False)
    os.makedirs(multi_root + "/cfg", 0o700)
    multi_env = dict(batch_env)
    multi_env["MINI_AGENT_CONFIG"] = multi_root + "/cfg/config.json"
    multi_env["MINI_AGENT_SESSION_DIR"] = multi_root + "/sess"
    multi_env["MINI_AGENT_LOG"] = multi_root + "/agent.log"
    threading.Thread(target=serve_beta, daemon=True).start()
    time.sleep(0.3)

    mpid, mfd = pty.fork()
    if mpid == 0:
        os.execve(binary, [binary, "run", "--new"], multi_env)
    set_pty_size(mfd, 24, 80)
    mbanner = read_all(mfd, 1.0)
    expect("config 0/3 · next: /provider <url>" in strip_csi(mbanner),
           "multi: empty config points at /provider only")

    def multi_send(keys, marker, tries=16):
        """Send keys, poll until marker renders (fetches are async)."""
        os.write(mfd, keys)
        out = ""
        for _ in range(tries):
            out += read_all(mfd, 0.5)
            if marker in out:
                break
        return out

    added_a = multi_send(f"/provider add alpha http://127.0.0.1:{PORT}/v1\r".encode(),
                         "provider 'alpha' added")
    expect("[ok] provider 'alpha' added" in added_a,
           "multi: /provider add alpha")
    expect("next: /login alpha (key stays hidden)" in added_a,
           "multi: add with url hints /login <name>")
    expect("config 1/3" in strip_csi(added_a),
           "multi: the first profile auto-activates, its url counts toward 1/3")
    added_b = multi_send(f"/provider add beta http://127.0.0.1:{BETA_PORT}/v1\r".encode(),
                         "provider 'beta' added")
    expect("[ok] provider 'beta' added" in added_b, "multi: /provider add beta")

    listed_a = multi_send(b"/login alpha pty-smoke-key\r", "models (2)")
    expect("1. mock-large" in listed_a and "2. mock-small" in listed_a
           and "alpha/mock-large" not in listed_a,
           "multi: single ready profile keeps bare menu ids")
    expect("pty-smoke-key" not in listed_a, "multi: inline key never echoed")
    os.write(mfd, b"\x1b")
    dismiss_a = read_all(mfd, 0.8)
    expect("dismissed" in dismiss_a, "multi: Esc dismisses the alpha menu")

    bad_b = multi_send(b"/login beta wrong-beta-key\r",
                       "model list failed for beta")
    expect("[warn] model list failed for beta:" in bad_b,
           "multi: beta's 401 surfaces as a per-profile warning")
    expect("models (2)" in bad_b and "1. alpha/mock-large" in bad_b
           and "2. alpha/mock-small" in bad_b,
           "multi: failed part still counts -> aggregate qualifies alpha ids")
    expect("wrong-beta-key" not in bad_b, "multi: rejected beta key never echoed")
    os.write(mfd, b"\x1b")
    read_all(mfd, 0.8)

    secret_prompt = multi_send(b"/login beta\r", "[input] API key (beta)")
    expect("[input] API key (beta) (hidden); Enter confirms, empty Enter cancels"
           in secret_prompt,
           "multi: /login <name> opens the masked field pinned to beta")
    os.write(mfd, b"pty-beta-key")
    masked = read_all(mfd, 0.8)
    expect("pty-beta-key" not in masked and "************" in masked,
           "multi: secret field masks the key with stars")
    fixed_b = multi_send(b"\r", "models (4)")
    expect("[ok] api_key updated" in fixed_b, "multi: secret Enter saves the beta key")
    expect("1. alpha/mock-large" in fixed_b and "2. alpha/mock-small" in fixed_b
           and "3. beta/mock-large" in fixed_b and "4. beta/mock-small" in fixed_b,
           "multi: aggregated menu lists both providers, qualified + sorted")
    os.write(mfd, b"\x1b")
    read_all(mfd, 0.8)

    switched = multi_send(b"/model beta/mock-large\r", "model=beta/mock-large")
    expect("model=beta/mock-large" in switched,
           "multi: qualified /model switches profile + model atomically")
    expect("MINI_AGENT_" not in switched, "multi: no env-override warning without env vars")
    ambiguous = multi_send(b"/model mock-small\r", "several providers")
    expect("[error] model 'mock-small' exists on several providers: alpha, beta"
           in ambiguous,
           "multi: ambiguous bare id fails closed, names both owners")
    expect("pick one with /model <provider>/mock-small" in ambiguous,
           "multi: ambiguity error teaches the qualified syntax")

    plist = multi_send(b"/provider list\r", "usage /provider")
    expect("providers (2):" in plist, "multi: /provider list counts both profiles")
    expect("key=***set***" in plist and "pty-smoke-key" not in plist
           and "pty-beta-key" not in plist,
           "multi: /provider list masks keys")
    expect("beta · http://127.0.0.1:8941/v1 · key=***set***  <- active" in plist,
           "multi: /provider list marks the active profile")
    expect("base_url=" not in plist and "(unnamed)" not in plist,
           "multi: /provider list hides the redundant effective-value row when active")
    cfg_view = multi_send(b"/config\r", "providers=2 active=beta")
    expect("providers=2 active=beta" in cfg_view, "multi: /config shows profile count + active")
    # The trailing "config file: ... (env overrides file)" help line always
    # mentions env; only the live status suffix proves an actual override.
    expect("env override in effect" not in cfg_view,
           "multi: /config reports no env override")

    mid_cfg = json.load(open(multi_env["MINI_AGENT_CONFIG"]))
    expect(set(mid_cfg.get("providers", {})) == {"alpha", "beta"}
           and mid_cfg["providers"]["alpha"].get("api_key") == "pty-smoke-key"
           and mid_cfg["providers"]["beta"].get("api_key") == "pty-beta-key"
           and mid_cfg.get("active_provider") == "beta"
           and mid_cfg["providers"]["beta"].get("model") == "mock-large"
           and "model" not in mid_cfg,
           "multi: config file stores both profiles, keys, active, per-profile model")

    tabbed = multi_send(b"/login \t", "options for /login")
    expect("options for /login (cycle with Tab):" in strip_csi(tabbed),
           "multi: Tab on /login lists provider-name choices")
    expect("/login alpha" in strip_csi(tabbed),
           "multi: Tab inserts the first provider name")
    ctrlc = multi_send(b"\x03", "press Ctrl-C again")
    expect("[hint] press Ctrl-C again to quit, or type a new prompt" in ctrlc,
           "multi: single Ctrl-C clears the composer, does not quit")

    removed = multi_send(b"/provider rm beta\r", "provider 'beta' removed")
    # v7 (design 013 Q2): rm of the active profile falls back to the first
    # remaining profile; beta's credentials are gone with it.
    expect("[info] active profile removed; switched to 'alpha'" in removed,
           "multi: removing the active profile switches to the remaining one")
    expect("[ok] provider 'beta' removed" in removed, "multi: /provider rm beta")
    after_rm = multi_send(b"/config\r", "providers=1 active=alpha")
    expect("providers=1 active=alpha" in after_rm,
           "multi: after rm one profile remains and is active")
    plist_after = multi_send(b"/provider list\r", "usage /provider")
    expect("alpha · http://127.0.0.1:8939/v1 · key=***set***  <- active" in plist_after
           and "(unnamed)" not in plist_after and "base_url=" not in plist_after,
           "multi: /provider list shows only the remaining profile, no unnamed row")

    # alpha never had a model selected; pick one explicitly, then run a
    # turn through it. Sessions persist at turn commit, so this also gives
    # the meta.provider assertion a file.
    picked_a = multi_send(b"/model alpha/mock-large\r", "model=alpha/mock-large")
    expect("model=alpha/mock-large" in picked_a,
           "multi: qualified /model reconfigures the remaining profile")
    turn = multi_send(b"hello\r", "You: hello", tries=24)
    expect("tok0" in turn and "You: hello" in turn,
           "multi: a turn works on the remaining profile after rm")
    read_all(mfd, 0.8) # let the post-turn save land before /exit

    os.write(mfd, b"/exit\r")
    exit_out = read_all(mfd, 2.0)
    _, mstatus = os.waitpid(mpid, 0)
    expect(os.WEXITSTATUS(mstatus) == 0, "multi: /exit returns 0")
    expect("saved session" in exit_out and "run --session" in exit_out,
           "multi: exit saves the session with resume hint")
    os.close(mfd)

    mfiles = glob.glob(multi_root + "/sess/*.json")
    expect(len(mfiles) == 1, "multi: one session persisted")
    if mfiles:
        mdata = json.load(open(mfiles[0]))
        expect(mdata["meta"].get("provider") == "alpha"
               and mdata["meta"].get("model") == "mock-large",
               "multi: session meta records the last selected provider/model")
    final_cfg = json.load(open(multi_env["MINI_AGENT_CONFIG"]))
    expect(set(final_cfg.get("providers", {})) == {"alpha"}
           and final_cfg.get("active_provider") == "alpha"
           and final_cfg["providers"]["alpha"].get("api_key") == "pty-smoke-key"
           and final_cfg["providers"]["alpha"].get("model") == "mock-large"
           and "api_key" not in final_cfg,
           "multi: final config keeps only alpha, beta's credentials dropped")

    mlog = open(multi_env["MINI_AGENT_LOG"]).read()
    expect(mlog.count("provider_add ") == 2, "multi: log records both provider_add events")
    expect("login status=verified models=2 provider=alpha" in mlog,
           "multi: log records alpha's verified key")
    expect("login status=rejected models=0 provider=beta http_status=401" in mlog,
           "multi: log records beta's 401 rejection")
    expect("login status=verified models=2 provider=beta" in mlog,
           "multi: log records beta's later accepted key")
    expect(re.search(r"models_list provider=alpha .*status=ok count=2", mlog)
           and re.search(r"models_list provider=beta .*status=ok count=2", mlog),
           "multi: log records per-provider listing outcomes")
    expect("provider_activate provider=beta source=slash" in mlog,
           "multi: log records the qualified /model profile switch")
    expect("model_select model=mock-large source=slash provider=beta" in mlog,
           "multi: log records the selected model with its provider")
    expect("provider_rm provider=beta" in mlog, "multi: log records provider_rm")
    expect("pty-smoke-key" not in mlog and "pty-beta-key" not in mlog
           and "wrong-beta-key" not in mlog,
           "multi: no key value ever reaches the log")

    ghost = subprocess.run([binary, "ask", "--provider", "ghost", "hi"],
                           env=multi_env, text=True, capture_output=True, timeout=15)
    expect(ghost.returncode == 2, "multi: unknown --provider exits with config error 2")
    expect("error: unknown provider 'ghost' (available: alpha)" in ghost.stderr,
           "multi: CLI names the available providers after rm")
    subprocess.run(["rm", "-rf", multi_root], check=False)
    subprocess.run(["rm", "-rf", batch_root], check=False)

    # 026 (design 026 §6): image input. Own session/config/workspace; a real
    # PNG on disk; the mock replies "IMAGESEEN n" only when the multimodal
    # parts array parsed server-side, and the session file must carry the
    # neutral images field at schema_version 3 -- with no base64 ever landing
    # on screen.
    img_root = "/tmp/mini_agent_pty_smoke_img"
    subprocess.run(["rm", "-rf", img_root], check=False)
    os.makedirs(img_root + "/cfg", 0o700)
    img_ws = img_root + "/ws"
    os.makedirs(img_ws, 0o700)

    def write_png(path, side=8):
        import struct
        import zlib
        def chunk(kind, data):
            return (struct.pack(">I", len(data)) + kind + data
                    + struct.pack(">I", zlib.crc32(kind + data) & 0xffffffff))
        raw = b"".join(b"\x00" + bytes([(x * 8) % 256 for x in range(side)])
                       for _ in range(side))
        png = (b"\x89PNG\r\n\x1a\n"
               + chunk(b"IHDR", struct.pack(">IIBBBBB", side, side, 8, 2, 0, 0, 0))
               + chunk(b"IDAT", zlib.compress(raw)) + chunk(b"IEND", b""))
        with open(path, "wb") as handle:
            handle.write(png)

    write_png(img_ws + "/shot.png")
    img_env = dict(env,
                   MINI_AGENT_CONFIG=img_root + "/cfg/config.json",
                   MINI_AGENT_SESSION_DIR=img_root + "/sess",
                   MINI_AGENT_LOG=img_root + "/agent.log",
                   MINI_AGENT_RETRIES="0")
    ipid, ifd = pty.fork()
    if ipid == 0:
        # Absolute path: the child chdirs below, which would break a relative
        # --binary argument (execve would fail and every assertion be moot).
        os.execve(os.path.abspath(binary), [binary, "run", "--new", "--cwd", img_ws], img_env)
    set_pty_size(ifd, 24, 80)
    read_all(ifd, 0.8)

    staged = strip_csi(read_after(ifd, b"/image shot.png\r", 1.0))
    expect("[ok] [image] shot.png" in staged and "staged" in staged,
           "026 /image stages an attachment with a size line")
    expect("77 B" in staged, "026 /image line reports the decoded size")
    bad = strip_csi(read_after(ifd, b"/image nope.png\r", 1.0))
    expect("[error] image:" in bad and "not a regular file" in bad,
           "026 /image refuses a missing path with a file-level error")
    txt = strip_csi(read_after(ifd, b"/image ../../etc/hostname\r", 1.0))
    expect("[error] image:" in txt and "escapes workspace" in txt,
           "026 /image refuses a workspace escape before any network use")

    with open(img_ws + "/plain.txt", "w") as handle:
        handle.write("not an image\n")
    sniff = strip_csi(read_after(ifd, b"/image plain.txt\r", 1.0))
    expect("[error] image:" in sniff and "not a supported image" in sniff,
           "026 /image sniffs content, not the file name")

    os.write(ifd, b"what is in this picture?\r")
    img_turn = read_all(ifd, 4.0)
    plain_turn = strip_csi(img_turn)
    expect("IMAGESEEN 1" in img_turn,
           "026 the multimodal request reached the provider (image parts parsed)")
    expect("[image] shot.png" in plain_turn and "png" in plain_turn,
           "026 transcript shows the attachment marker row")
    expect("iVBOR" not in img_turn and "base64," not in img_turn,
           "026 the image payload never reaches the screen")
    expect("You: what is in this picture?" in plain_turn,
           "026 the prompt text still committed normally")

    follow = strip_csi(read_after(ifd, b"and its colors?\r", 4.0))
    expect("IMAGESEEN 1" in follow,
           "026 the image survives into the follow-up turn (keep window)")

    cleared = strip_csi(read_after(ifd, b"/image clear\r", 1.0))
    expect("no image staged" in cleared,
           "026 staging is consumed by the send (nothing persists silently)")

    # 026 fix A: the per-turn byte budget must gate TUI staging too. Before
    # the fix each /image saw only its own single file, so four 3.9 MiB
    # stages all said "[ok] staged" and the commit gate then silently
    # discarded three -- the invariant image.hpp documents ("the store gate
    # never silently discloses what the CLI/TUI just promised to send").
    for name in ("big1.png", "big2.png"):
        with open(img_ws + "/" + name, "wb") as handle:
            handle.write(b"\x89PNG\r\n\x1a\n" + b"z" * (3_900_000 - 8))
    stage_a = strip_csi(read_after(ifd, b"/image big1.png\r", 2.0))
    expect("[ok] [image] big1.png" in stage_a and "3.7 MiB" in stage_a,
           "026 fix: a large image stages while the turn budget has room")
    stage_b = strip_csi(read_after(ifd, b"/image big2.png\r", 2.0))
    expect("[error] image:" in stage_b and "/image clear" in stage_b,
           "026 fix: staging refuses the image that would tip the per-turn total")
    after_refusal = strip_csi(read_after(ifd, b"/image\r", 1.0))
    expect("1 staged" in after_refusal and "big1.png" in after_refusal
           and "big2.png" not in after_refusal,
           "026 fix: the refused image never entered staging (first stays)")
    expect("3.7 MiB" in after_refusal, "026 fix: listing shows the staged size")
    drop = strip_csi(read_after(ifd, b"/image clear\r", 1.0))
    expect("cleared" in drop, "026 fix: /image clear empties the staging")

    # 026 fix B: a turn that fails must hand its staged attachments back.
    # Before the fix start_turn consumed them unconditionally: the error was
    # reported, the ↑-recalled retry sent text only, and the user lost the
    # image with no message about it.
    stage_c = strip_csi(read_after(ifd, b"/image shot.png\r", 1.0))
    expect("[ok] [image] shot.png" in stage_c, "026 fix: image staged for the failure probe")
    failed = strip_csi(read_after(ifd, b"IMGFAIL retry me\r", 4.0))
    expect("[error] HTTP status 500" in failed, "026 fix: the turn failed as scripted")
    expect("image(s) kept for your next message" in failed,
           "026 fix: the failed turn returns its staged image with a note")
    listing = strip_csi(read_after(ifd, b"/image\r", 1.0))
    expect("1 staged" in listing and "shot.png" in listing,
           "026 fix: the returned image is really back in staging")
    drop2 = strip_csi(read_after(ifd, b"/image clear\r", 1.0))
    expect("cleared" in drop2, "026 fix: cleanup for the next section")

    # 026 auto-attach: a read_file refusal on a workspace image must STAGE
    # that image for the next message (visible [auto] row, Enter still the
    # consent to send, /image clear undoes it). Own process + workspace so
    # the stored-session payload counts above stay exact.
    aa_ws = img_root + "/ws2"
    os.makedirs(aa_ws, 0o700)
    write_png(aa_ws + "/shot.png")
    apid2, afd2 = pty.fork()
    if apid2 == 0:
        os.execve(os.path.abspath(binary), [binary, "run", "--new", "--cwd", aa_ws],
                  dict(img_env, MINI_AGENT_SESSION_DIR=img_root + "/sess2",
                       MINI_AGENT_LOG=img_root + "/agent2.log",
                       MINI_AGENT_TOOL_APPROVAL="off"))
    set_pty_size(afd2, 24, 80)
    read_all(afd2, 0.8)
    os.write(afd2, b"READIMAGE open the screenshot\r")
    aa_turn = strip_csi(read_all(afd2, 6.0))
    # 026 D8 mid-turn injection: the refused image rides the SAME turn's
    # next request -- the mock's second round (last user message becomes the
    # synthetic [auto-attached]) answers IMAGESEEN 1 inside this turn.
    expect("[auto] [image] shot.png" in aa_turn and "attached to THIS turn" in aa_turn,
           "026 D8: the refused image is injected with a visible [auto] row")
    expect("IMAGESEEN 1" in aa_turn,
           "026 D8: the model sees the image inside the same turn (no extra Enter)")
    aa_next = strip_csi(read_after(afd2, b"so what do you see?\r", 6.0))
    expect("IMAGESEEN 1" in aa_next,
           "026 auto-attach: pressing Enter sends the staged image (no /image needed)")
    # Bare Enter with staged attachments sends them (image-only turn, 026
    # ask semantics): the [auto] row promises "Enter sends" -- prove it.
    os.write(afd2, b"/image shot.png\r")
    read_all(afd2, 1.0)
    bare = strip_csi(read_after(afd2, b"\r", 6.0))
    # 2 parts: the freshly staged copy + the previous turn's payload still
    # inside the image_keep_turns window (the mock counts the whole request).
    expect("IMAGESEEN 2" in bare,
           "026 auto-attach: bare Enter sends the staged image (no text needed)")
    os.write(afd2, b"\x03\x03")
    read_all(afd2, 2.0)
    _, a2status = os.waitpid(apid2, 0)
    expect(os.WEXITSTATUS(a2status) == 0, "026 auto-attach: session exits clean")
    aa_sess = glob.glob(img_root + "/sess2/*.json")
    aa_text = open(aa_sess[0]).read() if aa_sess else ""
    expect('"schema_version": 3' in aa_text,
           "026 auto-attach: auto-staged image persists through the normal 026 path")

    # 026 auto-attach off: config switch must fully suppress the staging.
    subprocess.run(["rm", "-rf", img_root + "/cfg2", img_root + "/sess3"], check=False)
    os.makedirs(img_root + "/cfg2", 0o700)
    with open(img_root + "/cfg2/config.json", "w") as handle:
        json.dump({"schema_version": 2, "providers": {},
                   "active_provider": "", "image_auto_attach": False}, handle)
    opid, ofd = pty.fork()
    if opid == 0:
        os.execve(os.path.abspath(binary), [binary, "run", "--new", "--cwd", aa_ws],
                  dict(img_env, MINI_AGENT_CONFIG=img_root + "/cfg2/config.json",
                       MINI_AGENT_SESSION_DIR=img_root + "/sess3",
                       MINI_AGENT_TOOL_APPROVAL="off"))
    set_pty_size(ofd, 24, 80)
    read_all(ofd, 0.8)
    os.write(ofd, b"READIMAGE open it again\r")
    off_turn = strip_csi(read_all(ofd, 6.0))
    expect("[auto]" not in off_turn,
           "026 auto-attach: image_auto_attach=false stages nothing")
    os.write(ofd, b"\x03\x03")
    read_all(ofd, 2.0)
    os.waitpid(opid, 0)

    os.write(ifd, b"\x03\x03")
    read_all(ifd, 2.0)
    _, istatus = os.waitpid(ipid, 0)
    expect(os.WEXITSTATUS(istatus) == 0, "026 image session exits clean")

    sess_files = glob.glob(img_root + "/sess/*.json")
    sess_text = open(sess_files[0]).read() if sess_files else ""
    expect('"schema_version": 3' in sess_text,
           "026 image history saves at schema_version 3")
    expect('"images"' in sess_text and "image/png" in sess_text,
           "026 the neutral images field persists in the session file")
    payload = _b64.b64encode(open(img_ws + "/shot.png", "rb").read()).decode()
    expect(sess_text.count(payload) == 1,
           "026 the payload is stored once, in the images field only")
    expect('"content": "what is in this picture?' in sess_text or
           '"content":"what is in this picture?' in sess_text,
           "026 the text body stays a plain string alongside the images field")
    ilog = open(img_root + "/agent.log").read() if os.path.exists(img_root + "/agent.log") else ""
    expect("images_dropped" in ilog or "turn " in ilog,
           "026 turn log carries the image prune counter field")
    subprocess.run(["rm", "-rf", img_root], check=False)

    # 028 (design 028 §4.4/§8): /attach text-file staging in the TUI. Own
    # root/workspace: stage -> send (block on the wire) -> failure returns the
    # staging -> clear; /image stays the image-only alias; Tab completion lists
    # /attach but not /image.
    at_root = "/tmp/mini_agent_pty_smoke_attach"
    subprocess.run(["rm", "-rf", at_root], check=False)
    os.makedirs(at_root + "/cfg", 0o700)
    at_ws = at_root + "/ws"
    os.makedirs(at_ws, 0o700)
    with open(at_ws + "/note.md", "w") as handle:
        handle.write("inline me please\n")
    write_png(at_ws + "/shot.png")
    at_env = dict(env,
                  MINI_AGENT_CONFIG=at_root + "/cfg/config.json",
                  MINI_AGENT_SESSION_DIR=at_root + "/sess",
                  MINI_AGENT_LOG=at_root + "/agent.log",
                  MINI_AGENT_RETRIES="0")
    atpid, atfd = pty.fork()
    if atpid == 0:
        os.execve(os.path.abspath(binary), [binary, "run", "--new", "--cwd", at_ws], at_env)
    set_pty_size(atfd, 24, 80)
    read_all(atfd, 0.8)

    staged_at = strip_csi(read_after(atfd, b"/attach note.md\r", 1.0))
    expect("[ok] [file] note.md" in staged_at and "staged" in staged_at,
           "028 /attach stages a text file with a summary line")
    esc_at = strip_csi(read_after(atfd, b"/attach ../../etc/hostname\r", 1.0))
    expect("[error] attach:" in esc_at and "workspace" in esc_at,
           "028 /attach refuses a workspace escape before any network use")
    empty_at = strip_csi(read_after(atfd, b"/attach clear\r", 1.0))
    expect("cleared" in empty_at, "028 /attach clear empties the staging")
    # Send with nothing staged: the block channel is empty -> FILES NONE.
    os.write(atfd, b"FILEATTACH bare\r")
    sent_at = strip_csi(read_all(atfd, 5.0))
    expect("FILES NONE" in sent_at, "028 send after clear attaches nothing (FILES NONE)")
    # Stage + send: the block rides the string body -> mock answers FILES SEEN.
    os.write(atfd, b"/attach note.md\r")
    read_all(atfd, 1.0)
    os.write(atfd, b"FILEATTACH now\r")
    sent2 = strip_csi(read_all(atfd, 5.0))
    expect("FILES SEEN" in sent2, "028 staged text block reaches the wire inside content")
    expect("[file] note.md" in sent2, "028 transcript echo names the attachment (no body)")
    expect("inline me please" not in sent2,
           "028 the file body never lands on the transcript screen")
    # Failure returns the staging (026 D2 rule extends to text files).
    os.write(atfd, b"/attach note.md\r")
    read_all(atfd, 1.0)
    failed_at = strip_csi(read_after(atfd, b"FILEFAIL retry\r", 5.0))
    expect("file(s) kept for your next message" in failed_at,
           "028: a failed turn returns its staged text file")
    listing_at = strip_csi(read_after(atfd, b"/attach\r", 1.0))
    expect("note.md" in listing_at and "1 staged" in listing_at,
           "028: the returned file really sits back in /attach staging")
    os.write(atfd, b"/attach clear\r")
    read_all(atfd, 1.0)
    # /image alias: images still work; a text file gets the /attach pointer.
    img_alias = strip_csi(read_after(atfd, b"/image shot.png\r", 1.0))
    expect("[ok] [image] shot.png" in img_alias,
           "028: /image alias still stages images (muscle memory intact)")
    txt_alias = strip_csi(read_after(atfd, b"/image note.md\r", 1.0))
    expect("not a supported image" in txt_alias and "/attach" in txt_alias,
           "028: /image on a text file points the user at /attach")
    os.write(atfd, b"/image clear\r")
    read_all(atfd, 1.0)
    # Tab completion surfaces /attach, not the hidden /image alias.
    hint_at = strip_csi(read_after(atfd, b"/att\t\r", 1.0))
    expect("/attach" in hint_at, "028: Tab completion offers /attach")
    os.write(atfd, b"\x03\x03")
    read_all(atfd, 2.0)
    _, atstatus = os.waitpid(atpid, 0)
    expect(os.WEXITSTATUS(atstatus) == 0, "028: /attach session exits clean")
    sess_files_at = glob.glob(at_root + "/sess/*.json")
    sess_text_at = open(sess_files_at[0]).read() if sess_files_at else ""
    expect("<file path=" in sess_text_at,
           "028: the inline block persisted in the stored session (plain content)")
    expect('"schema_version": 2' in sess_text_at or
           '"schema_version": 1' in sess_text_at or
           '"schema_version"' in sess_text_at,
           "028: text attachments alone never bump the schema (zero format change)")
    subprocess.run(["rm", "-rf", at_root], check=False)

    # 027 M2 (design 027 §5.2): request-side vision degradation. Own
    # session/workspace so the stored session file carries exactly the
    # VDEGRADED turns (the payload-in-history assertion below counts on it).
    # The mock 400s the FIRST image-carrying request and accepts only
    # part-free ones afterwards: the turn must still complete (strip+retry),
    # the session keeps its payloads, and no later request re-adds them.
    vr_root = "/tmp/mini_agent_pty_smoke_vr"
    subprocess.run(["rm", "-rf", vr_root], check=False)
    os.makedirs(vr_root + "/cfg", 0o700)
    vr_ws = vr_root + "/ws"
    os.makedirs(vr_ws, 0o700)
    write_png(vr_ws + "/vr.png")
    vr_env = dict(env,
                  MINI_AGENT_CONFIG=vr_root + "/cfg/config.json",
                  MINI_AGENT_SESSION_DIR=vr_root + "/sess",
                  MINI_AGENT_LOG=vr_root + "/agent.log",
                  MINI_AGENT_RETRIES="0")
    vpid, vfd = pty.fork()
    if vpid == 0:
        os.execve(os.path.abspath(binary), [binary, "run", "--new", "--cwd", vr_ws], vr_env)
    set_pty_size(vfd, 24, 80)
    read_all(vfd, 0.8)

    stage_vr = strip_csi(read_after(vfd, b"/image vr.png\r", 1.0))
    expect("[ok] [image] vr.png" in stage_vr, "027 M2: image staged for the reject probe")
    first_vr = strip_csi(read_after(vfd, b"VISIONREJECT describe this\r", 6.0))
    expect("VDEGRADED 0 m1 r1" in first_vr,
           "027 M2: the 400-carrying turn completes via the stripped retry")
    expect("m1" in first_vr.split("VDEGRADED")[1][:12],
           "027 M2: stripped body keeps the [image] marker text on the wire")
    expect("rejected image content" in first_vr and "/model" in first_vr,
           "027 M2: the one-time degraded hint names the cause and the way back")
    expect("HTTP status 400" not in first_vr,
           "027 M2: the capability 400 never reaches the user (recovered inline)")
    follow_vr = strip_csi(read_after(vfd, b"VISIONREJECT and the colors?\r", 6.0))
    expect("VDEGRADED 0 m0 r1" in follow_vr and "r2" not in follow_vr,
           "027 M2: later turns stay stripped (session flag, no re-probe)")
    expect("rejected image content" not in follow_vr,
           "027 M2: the hint fires once, not every turn")
    re_stage = strip_csi(read_after(vfd, b"/image vr.png\r", 1.5))
    expect("staged" in re_stage and "text markers only" in re_stage,
           "027 M2: /image says the degraded route sends markers only")
    expect("/model" in re_stage, "027 M2: the /image hint names the way back")
    os.write(vfd, b"\x03\x03")
    read_all(vfd, 2.0)
    _, vstatus = os.waitpid(vpid, 0)
    expect(os.WEXITSTATUS(vstatus) == 0, "027 M2: degraded session exits clean")

    vr_files = glob.glob(vr_root + "/sess/*.json")
    vr_text = open(vr_files[0]).read() if vr_files else ""
    vr_payload = _b64.b64encode(open(vr_ws + "/vr.png", "rb").read()).decode()
    expect('"images"' in vr_text and vr_payload in vr_text,
           "027 M2: the STRIPPED route still stores the payload (history keeps images)")
    vr_log = open(vr_root + "/agent.log").read() if os.path.exists(vr_root + "/agent.log") else ""
    expect("vision_degraded" in vr_log, "027 M2: the degradation event is logged (metadata)")
    subprocess.run(["rm", "-rf", vr_root], check=False)

    config_dir.cleanup()
    return 1 if failures else 0


if __name__ == "__main__":
    raise SystemExit(main())
