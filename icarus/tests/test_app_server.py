"""Process-level checks. No user credentials, Codex installation or live model."""
import http.server
import json
import os
from pathlib import Path
import sqlite3
import subprocess
import sys
import tempfile
import threading

ICARUS = Path(sys.argv[1]).resolve()


class Provider(http.server.BaseHTTPRequestHandler):
    requests = []

    def do_POST(self):
        body = json.loads(self.rfile.read(int(self.headers["Content-Length"])))
        self.requests.append((self.path, body))
        self.send_response(200)
        self.send_header("Content-Type", "text/event-stream")
        self.end_headers()
        if len(self.requests) in (1, 4):
            fn = dict(name="app_ui_control", arguments='{"command":"app.geometry"}')
            tool = dict(id="call_test", index=0, type="function", function=fn)
            parts = [(dict(role="assistant", tool_calls=[tool]), "tool_calls")]
        else:
            parts = [(dict(role="assistant", content="OK"), None), ({}, "stop")]
        for delta, reason in parts:
            choice = dict(index=0, delta=delta, finish_reason=reason)
            chunk = json.dumps(dict(id="response", model="strata", choices=[choice]))
            self.wfile.write(f"data: {chunk}\n\n".encode())
        self.wfile.write(b"data: [DONE]\n\n")


def check_server(root, env):
    proc = subprocess.Popen([ICARUS, "app-server"], stdin=subprocess.PIPE,
                            stdout=subprocess.PIPE, text=True, cwd=root, env=env)

    def send(**frame):
        print(json.dumps(frame), file=proc.stdin, flush=True)

    def read():
        line = proc.stdout.readline()
        assert line, "unexpected EOF"
        return json.loads(line)

    def request(i, method, **params):
        send(id=i, method=method, params=params)
        while True:
            frame = read()
            if frame.get("id") == i:
                return frame
            assert frame["method"] in ("icarus/catalog", "icarus/state", "icarus/stats"), frame

    try:
        print("{", file=proc.stdin, flush=True)
        assert read()["error"]["code"] == -32700
        assert "error" in request(1, "model/list")
        assert request(2, "initialize")["result"]["protocolVersion"] == 1
        send(method="initialized")
        assert request(3, "model/list")["result"]["data"] == []
        with http.server.ThreadingHTTPServer(("127.0.0.1", 0), Provider) as server:
            threading.Thread(target=server.serve_forever, daemon=True).start()
            with sqlite3.connect(root / "data/daedalus/daedalus.db") as db:
                db.execute("INSERT INTO providers(name,host,api_key,plugin) VALUES('strata',?,'','strata')",
                           (f"http://127.0.0.1:{server.server_port}",))
                db.execute("INSERT INTO models VALUES('fixture','strata','strata',128000,0)")
            tool = dict(type="function", function=dict(name="app_ui_control",
                        description="Fixture", parameters=dict(type="object")))
            opened = request(4, "thread/start", cwd=str(root), model="fixture",
                             hostTools=[tool], mcp=False)
            thread = opened["result"]["thread"]["id"]
            assert "error" in request(5, "turn/start", threadId="wrong")
            for i in (6, 7):
                turn = request(i, "turn/start", threadId=thread,
                               input=[dict(type="text", text=f"question {i}")])
                tid = turn["result"]["turn"]["id"]
                text = ""
                while True:
                    frame = read()
                    name, params = frame["method"], frame["params"]
                    assert params["turnId"] == tid
                    if name == "icarus/hostTool":
                        assert params["name"] == "app_ui_control"
                        send(id=frame["id"], result=dict(status="ok", text="BRIDGE_OK"))
                    elif name == "item/agentMessage/delta":
                        text += params["delta"]
                    elif name == "turn/completed":
                        assert params["turn"]["status"] == "completed"
                        break
                assert text == "OK"
            # Stop must work even while the server waits on a host request.
            turn = request(8, "turn/start", threadId=thread,
                           input=[dict(type="text", text="interrupt test")])
            tid = turn["result"]["turn"]["id"]
            while read()["method"] != "icarus/hostTool":
                pass
            assert "error" in request(9, "turn/steer", threadId=thread,
                                      expectedTurnId="stale", input=[dict(type="text", text="wrong")])
            assert "result" in request(10, "turn/steer", threadId=thread,
                                       expectedTurnId=tid, input=[dict(type="text", text="steer")])
            send(id=11, method="turn/interrupt", params=dict(threadId=thread, turnId=tid))
            while True:
                frame = read()
                if frame.get("method") == "turn/completed":
                    assert frame["params"]["turn"]["status"] == "interrupted"
                    break
            server.shutdown()
            assert len(Provider.requests) == 4
            assert all(path == "/v1/chat/completions" for path, _ in Provider.requests)
            assert "BRIDGE_OK" in str(Provider.requests[1][1]["messages"])
            assert "question 6" in str(Provider.requests[2][1]["messages"])
    finally:
        proc.stdin.close()
        assert proc.wait(timeout=8) == 0


def check_client(root, env):
    # A streamed response, a reverse request, and a final item
    # repeating the deltas. Piped input must never approve a command.
    fake = root / "codex"
    fake.write_text("""#!/usr/bin/env python3
import json, sys
def read():
    return json.loads(input())
def reply(i, **result):
    print(json.dumps(dict(id=i,result=result)),flush=True)
def event(method,**params):
    print(json.dumps(dict(method=method,params=dict(threadId="A",turnId="B",**params))),flush=True)
reply(read()['id'],userAgent="test")
assert read()['method']=="initialized"
msg=read()
reply(msg['id'],thread=dict(id="A"),model=None,sandbox=dict(type="readOnly"),cwd=msg["params"]["cwd"])
reply(read()['id'],turn=dict(id="B"))
print(json.dumps(dict(id="decision",method="item/commandExecution/requestApproval",
    params=dict(threadId="A",turnId="B",command="never execute"))),flush=True)
assert read()==dict(id="decision",result=dict(decision="decline"))
event("item/agentMessage/delta",delta="ROUTE")
event("item/completed",item=dict(type="agentMessage",text="ROUTE"))
event("turn/completed",turn=dict(id="B",status="completed",error=None))
""")
    fake.chmod(0o700)
    args = [ICARUS, "--engine", "codex", str(root)]
    result = subprocess.run(args, input="hi\n/quit\n", text=True, env=env,
                            capture_output=True, timeout=10)
    assert result.returncode == 0 and result.stdout.strip() == "ROUTE", result
    fixture = fake.read_text()
    # A workspace-write client must reject an unsolicited full-access session.
    for sandbox in ('None', 'dict(type="dangerFullAccess")'):
        fake.write_text(fixture.replace('sandbox=dict(type="readOnly")', 'sandbox=' + sandbox))
        rejected = subprocess.run(args, input="hi\n", text=True, env=env, capture_output=True, timeout=5)
        assert rejected.returncode != 0 and "sandbox" in rejected.stderr, rejected
    fake.write_text("#!/bin/sh\nexit 1\n")
    assert subprocess.run(args, input="hi\n", text=True, env=env, timeout=5).returncode != 0


with tempfile.TemporaryDirectory() as directory:
    root = Path(directory)
    env = dict(HOME=directory, PATH=directory + os.pathsep + os.environ["PATH"],
               XDG_DATA_HOME=str(root / "data"), XDG_CONFIG_HOME=str(root / "config"))
    check_server(root, env)
    check_client(root, env)
