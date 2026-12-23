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
    decision = None

    def do_GET(self):
        assert self.path == "/v1/models"
        self.send_response(200)
        self.send_header("Content-Type", "application/json")
        self.end_headers()
        self.wfile.write(b'{"object":"list","data":[{"id":"local-test","object":"model","owned_by":"local","created":1,"context_length":32768}]}')

    def do_POST(self):
        body = json.loads(self.rfile.read(int(self.headers["Content-Length"])))
        self.requests.append((self.path, body))
        self.send_response(200)
        self.send_header("Content-Type", "text/event-stream")
        self.end_headers()
        if Provider.decision == "create":
            Provider.decision = None
            fn = dict(name="create_goal", arguments=json.dumps(dict(objective="--turns 99 literal", token_budget=50000)))
            tool = dict(id=f"create_{len(self.requests)}", index=0, type="function", function=fn)
            parts = [(dict(role="assistant", tool_calls=[tool]), "tool_calls")]
        elif Provider.decision == "work":
            Provider.decision = "progress"
            fn = dict(name="app_ui_control", arguments='{"command":"app.geometry"}')
            tool = dict(id="call_work", index=0, type="function", function=fn)
            parts = [(dict(role="assistant", tool_calls=[tool]), "tool_calls")]
        elif Provider.decision:
            args = dict(status=Provider.decision)
            if Provider.decision != "paused":
                args["evidence"] = "fixture checked"
            fn = dict(name="update_goal", arguments=json.dumps(args))
            Provider.decision = None
            tool = dict(id="call_goal", index=0, type="function", function=fn)
            parts = [(dict(role="assistant", tool_calls=[tool]), "tool_calls")]
        elif len(self.requests) in (1, 4):
            fn = dict(name="app_ui_control", arguments='{"command":"app.geometry"}')
            tool = dict(id="call_test", index=0, type="function", function=fn)
            parts = [(dict(role="assistant", tool_calls=[tool]), "tool_calls")]
        else:
            parts = [(dict(role="assistant", content="OK"), None), ({}, "stop")]
        for delta, reason in parts:
            choice = dict(index=0, delta=delta, finish_reason=reason)
            chunk = json.dumps(dict(id="response", model="strata", choices=[choice]))
            self.wfile.write(f"data: {chunk}\n\n".encode())
        usage = dict(prompt_tokens=100, completion_tokens=20, total_tokens=120,
                     prompt_tokens_details=dict(cached_tokens=80))
        frame = json.dumps(dict(id="response", model="strata", choices=[], usage=usage))
        self.wfile.write(f"data: {frame}\n\n".encode())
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
                db.execute("INSERT INTO models VALUES('fixture','strata','generic-local',128000,0)")
                db.execute("INSERT INTO providers(name,host,api_key,plugin) VALUES('legacy','https://api.kimi.com','','moonshot')")
                db.execute("INSERT INTO models VALUES('old','legacy','kimi',128000,0)")
                db.execute("INSERT INTO models VALUES('qwen','strata','qwen3.8-flash-next-iq3_xxs',128000,0)")
                for name, plugin, key in [('Ollama', 'openai-compatible', 'ollama'), ('LM Studio', 'lmstudio', '')]:
                    db.execute("insert into providers(name,host,api_key,plugin) values(?,?,?,?)",
                               (name, f"http://127.0.0.1:{server.server_port}", key, plugin))
            for name in ['Ollama', 'LM Studio', 'strata']:
                result = request(39, 'icarus/discover', provider=name)
                assert 'result' in result and result['result']['models'][0]['id'] == 'local-test', result
            assert 'error' in request(39, 'icarus/discover', provider='legacy')
            listing = {m['id']:m for m in request(40,"model/list")["result"]["data"]}
            assert set(listing) == {"fixture","qwen"}
            assert [e["reasoningEffort"] for e in listing["qwen"]["supportedReasoningEfforts"]] == ["None","Low","High"]
            assert listing["fixture"]["supportedReasoningEfforts"] == []
            assert "error" in request(43,"thread/start",cwd=str(root),model="qwen",thinking="Max")
            assert "error" in request(41,"thread/start",cwd=str(root),model="old")
            assert request(42,"icarus/history",cwd=str(root))["result"]["entries"] == []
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
            assert len(Provider.requests) == 4
            def goal(cmd):
                return request(81, "icarus/goal", threadId=thread, command=cmd)["result"]
            assert "error" in request(80, "icarus/goal", threadId=thread, command="create --image")
            assert goal("/goal create --turns 4 --seconds 80 --image sample.png MVP")["goalPending"]
            assert goal("status")["goal"]["timeBudget"] == 80
            assert goal("next verify")["queue"] == ["verify"]
            assert not goal("pause")["goalPending"]
            assert goal("limit 1")["goal"]["turnLimit"] == 1
            assert goal("resume")["goalPending"]
            request(82, "icarus/drain", threadId=thread)
            while True:
                frame = read()
                if frame.get("method") == "turn/completed":
                    assert not frame["params"]["turn"]["goalPending"]
                    break
            assert goal("status")["goal"]["status"] == "budgetLimited"
            assert "update_goal" in str(Provider.requests[-1][1]["tools"])
            assert "MVP" in str(Provider.requests[-1][1]["messages"])
            assert "read_image: sample.png" in str(Provider.requests[-1][1]["messages"])
            assert "error" in request(83,"icarus/goal",threadId=thread,command="resume")
            assert goal("clear")["goal"] is None
            assert goal("replace first")["goalPending"]
            Provider.decision = "complete"
            request(84, "icarus/drain", threadId=thread)
            while True:
                frame = read()
                if frame.get("method") == "turn/completed":
                    assert frame["params"]["turn"]["goalPending"]
                    break
            state = goal("status")
            assert state["goal"]["objective"] == "verify" and not state["queue"], state
            assert state["history"][0]["status"] == "complete"
            assert goal("limit 1")["goalPending"]
            Provider.decision = "work"
            request(85, "icarus/drain", threadId=thread)
            while True:
                frame = read()
                if frame.get("method") == "icarus/hostTool":
                    send(id=frame["id"], result=dict(status="success", text="fixture checked"))
                if frame.get("method") == "turn/completed":
                    assert not frame["params"]["turn"]["goalPending"]
                    break
            assert goal("status")["goal"]["status"] == "budgetLimited"
            assert not goal("limit 3")["goalPending"]
            assert goal("resume")["goalPending"]
            Provider.decision = "work"
            turn = request(86, "icarus/drain", threadId=thread)
            while read()["method"] != "icarus/hostTool":
                pass
            send(method="icarus/goals/refresh")
            while True:
                snapshot = read()
                if snapshot.get("method") == "icarus/goals":
                    assert snapshot["params"]["state"]["goal"]["objective"] == "verify"
                    break
            send(id=87, method="turn/interrupt",
                 params=dict(threadId=thread, turnId=turn["result"]["turn"]["id"]))
            while True:
                frame = read()
                if frame.get("method") == "turn/completed":
                    assert frame["params"]["turn"]["status"] == "interrupted"
                    assert not frame["params"]["turn"]["goalPending"]
                    break
            assert goal("status")["goal"]["status"] == "paused"
            def chat_goal(decision):
                Provider.decision = decision
                request(88, "turn/start", threadId=thread,
                        input=[dict(type="text", text=decision)])
                while True:
                    frame = read()
                    if frame.get("method") == "turn/completed":
                        return frame["params"]["turn"]["goalPending"]

            assert not chat_goal("create")
            assert goal("status")["goal"]["status"] == "paused"
            assert goal("clear")["goal"] is None
            assert chat_goal("create")
            assert "create_goal" in str(Provider.requests[-1][1]["tools"])
            created = goal("status")["goal"]
            assert created["objective"] == "--turns 99 literal" and created["turnLimit"] == 20
            assert created["tokenBudget"] == 50000 and created["tokensUsed"] == 40, created
            assert chat_goal("progress")
            assert goal("status")["goal"]["note"] == "fixture checked"
            assert not chat_goal("paused")
            assert goal("status")["goal"]["status"] == "paused"
            assert goal("resume")["goalPending"]
            assert not chat_goal("complete")
            completed = goal("status")["goal"]
            assert completed["status"] == "complete" and completed["note"] == "fixture checked"
            assert completed["tokensUsed"] == 200, completed
            assert "completionBudgetReport" in str(Provider.requests[-1][1]["messages"])
            assert goal("edit revised")["goalPending"]
            assert "tokenBudget" not in goal("budget off")["goal"]
            for step in range(3):
                request(89, "icarus/drain", threadId=thread)
                while True:
                    frame = read()
                    if frame.get("method") == "turn/completed":
                        assert frame["params"]["turn"]["goalPending"] == (step < 2)
                        break
            assert goal("status")["goal"]["status"] == "blocked"
            assert "stalledTurns" not in goal("resume")["goal"]
            def rpc(action, **params):
                return request(90, "thread/goal/" + action, threadId=thread, **params)

            assert rpc("get")["result"]["goal"]["threadId"] == thread
            assert "error" in rpc("set", status="paused")
            assert "error" in rpc("set", origin="user", objective="discard", tokenBudget=-1)
            assert rpc("get")["result"]["goal"]["objective"] == "revised"
            long_text = "測試" * 2500
            changed = rpc("set", origin="user", objective=long_text, tokenBudget=8000, status="paused")
            assert changed["result"]["goal"]["objective"] == long_text
            assert read()["method"] == "thread/goal/updated"
            assert rpc("set", origin="user", tokenBudget=None, status="active")["result"]["goalPending"]
            assert read()["params"]["goal"]["tokenBudget"] is None
            assert rpc("clear", origin="user")["result"]["cleared"]
            assert read()["method"] == "thread/goal/cleared"
            assert rpc("get")["result"]["goal"] is None
            server.shutdown()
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
reply(msg['id'],thread=dict(id="A"),model=None,sandbox=dict(type="workspaceWrite"),cwd=msg["params"]["cwd"])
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
    # Codex starts its own goal turn. Never submit a duplicate prompt.
    fake.write_text(fixture.split("reply(read()['id'],turn=")[0] + """
msg=read()
assert msg["method"]=="thread/goal/get"
reply(msg["id"],goal=None)
msg=read()
assert msg["method"]=="thread/goal/set" and msg["params"]["origin"]=="user"
g=dict(objective="MVP",status="active")
event("turn/started",turn=dict(id="B"))
reply(msg["id"],goal=g)
event("item/agentMessage/delta",delta="AUTONOMOUS")
event("thread/goal/updated",goal=dict(g,status="complete"))
event("turn/completed",turn=dict(id="B",status="completed"))
msg=read()
assert msg["method"]=="thread/goal/get"
reply(msg["id"],goal=dict(g,status="complete"))
""")
    result = subprocess.run(args, input="/goal MVP\n/goals\n/quit\n", text=True, env=env,
                            capture_output=True, timeout=10)
    assert result.returncode == 0 and result.stdout.count("AUTONOMOUS")==1 and "complete" in result.stdout, result
    # A workspace-write client must reject any mismatch, including a silent downgrade.
    for sandbox in ('None', 'dict(type="readOnly")', 'dict(type="dangerFullAccess")'):
        fake.write_text(fixture.replace('sandbox=dict(type="workspaceWrite")', 'sandbox=' + sandbox))
        rejected = subprocess.run(args, input="hi\n", text=True, env=env, capture_output=True, timeout=5)
        assert rejected.returncode != 0 and "sandbox" in rejected.stderr, rejected
    fake.write_text("#!/bin/sh\nexit 1\n")
    assert subprocess.run(args, input="hi\n", text=True, env=env, timeout=5).returncode != 0


with tempfile.TemporaryDirectory() as directory:
    root = Path(directory)
    env = dict(HOME=directory, PATH=directory + os.pathsep + os.environ["PATH"],
               XDG_DATA_HOME=str(root / "data"), XDG_CONFIG_HOME=str(root / "config"))
    check_server(root, env)
    cli = subprocess.run([ICARUS, "--plain", "--model", "fixture", str(root)],
                         input="/goal create --tokens 70000 First\n/goal pause\n/goal edit\nSecond\n/goals\n/quit\n",
                         text=True, cwd=root, env=env, capture_output=True, timeout=12)
    assert cli.returncode == 0 and "paused · Second" in cli.stdout, cli
    assert "Remaining tokens: 70000" in cli.stdout and "Turns: 1" not in cli.stdout, cli
    check_client(root, env)
