"""Isolated GTK frontend with deterministic CLI fixtures. No live accounts."""
import concurrent.futures
import http.server
import threading
import sqlite3
import json
import os
from pathlib import Path
import shutil
import socket
import subprocess
import sys
import tempfile
import time
import urllib.request


class LocalModel(http.server.BaseHTTPRequestHandler):
    """Use the actual Icarus agent and MCP client with deterministic SSE."""
    requests = []

    def do_POST(self):
        body = json.loads(self.rfile.read(int(self.headers['Content-Length'])))
        self.requests.append(body)
        self.send_response(200)
        self.send_header('Content-Type', 'text/event-stream')
        self.end_headers()
        if len(self.requests) == 1:
            fn = dict(name='mcp__monkeybyte__workspace_info', arguments='{}')
            tool = dict(id='call_workspace', index=0, type='function', function=fn)
            parts = [(dict(role='assistant', tool_calls=[tool]), 'tool_calls')]
        else:
            parts = [(dict(role='assistant', content='WORKS'), None), ({}, 'stop')]
        for delta, reason in parts:
            choice = dict(index=0, delta=delta, finish_reason=reason)
            chunk = json.dumps(dict(id='reply', model='generic-local', choices=[choice]))
            self.wfile.write(f'data: {chunk}\n\n'.encode())
        self.wfile.write(b'data: [DONE]\n\n')


def call(command, **args):
    body = json.dumps(dict(command=command, args=args)).encode()
    with urllib.request.urlopen(f'http://127.0.0.1:{port}/api/ui/control', body, timeout=25) as response:
        return json.load(response)


def ready(engine):
    for _ in range(120):
        assert child.poll() is None
        try:
            state = call('chat.state')
            if state.get('engine') == engine and not state['history_loading'] and not state['discovering']:
                return state
        except OSError:
            pass
        time.sleep(.1)
    raise AssertionError(f'{engine} not ready')


with tempfile.TemporaryDirectory(prefix='mb-cli-ui-') as home:
    root = Path(home)
    (root / '.kimi-code').mkdir()
    profile = root / '.kimi-code/mcp.json'
    profile.write_text('{"mcpServers":{}}')
    (root / 'data/monkeybyte').mkdir(parents=True)
    with sqlite3.connect(root / 'data/monkeybyte/monkeybyte.db') as db:
        db.execute("create table settings(key text primary key,value text not null)")
        db.execute("insert into settings values('codex.sandbox','read-only')")
    ws = root / 'project'
    ws.mkdir()
    (root / 'outside.txt').write_text('Do not open')
    (ws / 'hello.txt').write_text('Héllo')
    for name in ['codex', 'kimi']:
        path = root / name
        shutil.copyfile(Path(__file__).with_name('cli_fixture.py'), path)
        path.chmod(0o700)
    with socket.socket() as sock:
        sock.bind(('127.0.0.1', 0))
        port = sock.getsockname()[1]
    env = dict(HOME=home, XDG_DATA_HOME=home+'/data', XDG_CONFIG_HOME=home+'/config',
               XDG_CACHE_HOME=home+'/cache', GSETTINGS_SCHEMA_DIR=sys.argv[2],
               GSETTINGS_BACKEND='memory', MONKEYBYTE_CONTROL_PORT=str(port),
               GSK_RENDERER='cairo', GTK_A11Y='none', PATH=home+':'+os.environ['PATH'],
               DISPLAY=os.environ['DISPLAY'], LANG='C.UTF-8')
    server = http.server.ThreadingHTTPServer(('127.0.0.1', 0), LocalModel)
    threading.Thread(target=server.serve_forever, daemon=True).start()
    subprocess.run([sys.argv[3], 'app-server'], cwd=home, env=env, check=True,
                   input=b'{"id":1,"method":"initialize"}\n{"id":2,"method":"model/list"}\n')
    with sqlite3.connect(root / 'data/daedalus/daedalus.db') as db:
        db.execute("insert into providers(name,host,api_key,plugin) values('strata',?,'','strata')",
                   (f'http://127.0.0.1:{server.server_port}',))
        db.execute("insert into models values('fixture','strata','generic-local',128000,0)")
    child = subprocess.Popen([sys.argv[1], ws], env=env, cwd=home)
    try:
        ready('icarus')
        assert call('chat.send', text='test workspace', timeout_s=20)['reason'] == 'done'
        first, second = LocalModel.requests
        names = {entry['function']['name'] for entry in first['tools']}
        expected = {'app_ui_control', 'brain', 'vault', 'web_fetch', 'web_search', 'editor_open',
                    'browser_open', 'browser_read', 'editor_replace_selection', 'editor_selection', 'workspace_info'}
        assert {'mcp__monkeybyte__' + name for name in expected} <= names, names
        assert not expected.intersection(names), names
        assert any(m.get('role') == 'tool' and str(ws) in str(m) for m in second['messages'])
        for engine in ('codex', 'kimi'):
            assert call('chat.engine', engine=engine)['ok']
            state = ready(engine)
            assert state['thinking_levels'] == ['low'], state
            expected_usage = ('Weekly 80%' if engine == 'codex' else '5h 99% · Weekly 40% · Code/mo 5% · Monthly 75%')
            for _ in range(30):
                usage = call('app.usage')['text']
                if expected_usage in usage:
                    break
                time.sleep(.05)
            assert expected_usage in usage and 'Tokens' not in usage, usage
            if engine == 'kimi':
                with concurrent.futures.ThreadPoolExecutor() as pool:
                    pending = pool.submit(call, 'chat.send', text='test', timeout_s=15)
                    for _ in range(60):
                        time.sleep(.1)
                        if call('chat.steer', text='correct')['ok']:
                            break
                    else:
                        raise AssertionError('No active KAP turn')
                    result = pending.result()
            else:
                result = call('chat.send', text='test', timeout_s=15)
            assert result['reason'] == 'done', result
            for _ in range(30):
                if 'WORKS' in str(call('chat.state')['visible_text']):
                    break
                time.sleep(.1)
            else:
                raise AssertionError("No streamed response")
            usage = call('app.usage')['text']
            if engine == 'codex':
                assert usage == ' · Tokens 48k · Cached 42k · Weekly 78%', usage
            else:
                assert usage == ' · Tokens 720 · Cached 400 · ' + expected_usage, usage
            if engine == 'kimi':
                with concurrent.futures.ThreadPoolExecutor() as pool:
                    pending = pool.submit(call, 'chat.send', text='interrupt test', timeout_s=15)
                    for _ in range(50):
                        if call('chat.state').get('processing'):
                            break
                        time.sleep(.1)
                    time.sleep(.3)
                    assert call('chat.cancel')['cancelled']
                    assert pending.result()['reason'] == 'cancelled'
                assert call('chat.engine', engine='codex')['ok']
                ready('codex')
                assert call('chat.engine', engine='kimi')['ok']
                ready('kimi')
                for _ in range(30):
                    if 'RESTORED' in str(call('chat.state')['visible_text']):
                        break
                    time.sleep(.1)
                else:
                    raise AssertionError("No Kimi session replay")
            assert profile.read_text() == '{"mcpServers":{}}'
            assert call('chat.clear')['ok']
            for _ in range(30):
                usage = call('app.usage')['text']
                if 'Tokens' not in usage:
                    break
                time.sleep(.05)
            assert 'Weekly' in usage and 'Tokens' not in usage, usage
            assert (ws / 'hello.txt').read_text() == 'Héllo'
        assert call('chat.engine', engine='icarus')['ok']
        ready('icarus')
    finally:
        server.shutdown()
        server.server_close()
        if child.poll() is None:
            child.terminate()
        child.wait(timeout=8)
